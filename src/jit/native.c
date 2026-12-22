/*
 * TinyPy native baseline JIT: RegVM register bytecode -> SLJIT machine code.
 *
 * Compilation model
 * -----------------
 * A function is compiled once it (or one of its loops) becomes hot. Native code
 * operates directly on the frame's RegVM registers (py_TValue array in S0), so
 * the interpreter and native code always share one precise state:
 *
 *  - numeric arithmetic/comparisons form LIR "islands" (straight-line) or
 *    "regions" (spanning forward branches and a loop headed by their first
 *    PC) that are register-allocated with the graph-coloring allocator.
 *    Register writes are deferred while nothing can observe them; every guard
 *    carries a resume state whose exit stub performs the pending writes, so
 *    RegVM still resumes at the failing bytecode with the exact state;
 *  - other control flow, constants, moves and range iteration are emitted directly;
 *  - globals and attributes run natively through the RegVM's inline caches;
 *  - CALL and LOAD_METHOD call back into the RegVM's own implementation
 *    (the RegVM__jit_step_fn() helpers) and continue natively after
 *    the callee returns; an exception leaves through a precise error exit.
 *    Small callees (field reads, numeric code, a final list store) are
 *    inlined instead, falling back to the call on any failed speculation;
 *  - exact-list loads/stores have guarded native paths and generic helpers;
 *  - every other opcode is a side exit: native code returns to the interpreter
 *    at that PC, which executes it and later re-enters native code at the next
 *    hot loop header. A function is therefore never rejected just because it
 *    contains an unsupported operation somewhere.
 *
 * Helper calls may run arbitrary Python code (and the GC). That is safe because
 * no value lives only in a machine register across a helper call: islands and
 * regions never contain one and perform their pending writes when they end,
 * and the per-entry state that the callee may invalidate (inline cache array,
 * type_version) is refreshed by the helper wrapper before native code continues.
 *
 * Native entries happen at PC 0 (function entry) or at loop headers. Entries
 * that repeatedly return without doing native work are disabled at runtime.
 */
#include "tinypy/common/xxhash.h"
#include "tinypy/interpreter/memo.h"
#include "tinypy/compiler/arena.h"
#include "tinypy/jit/native.h"

#include "tinypy/interpreter/jitbridge.h"
#include "tinypy/interpreter/regbytecode.h"
#include "tinypy/interpreter/regfusion.h"
#include "tinypy/interpreter/regprofile.h"
#include "tinypy/interpreter/regvm.h"
#include "tinypy/interpreter/regvm_slow.h"
#include "tinypy/interpreter/shape.h"
#include "tinypy/interpreter/typeinfo.h"
#include "tinypy/interpreter/types.h"
#include "tinypy/common/dmath.h"
#include "tinypy/objects/namedict.h"
#include "tinypy/jit/escape.h"
#include "tinypy/jit/lir.h"
#include "tinypy/jit/backend.h"
#include "tinypy/jit/optimizer.h"
#include "tinypy/jit/scratch.h"
#include "tinypy/jit/regalloc.h"
#include "tinypy/jit/scalar.h"
#include "tinypy/objects/base.h"
#include "tinypy/objects/iterator.h"
#include "tinypy/objects/object.h"
#include "sljitLir.h"

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void* tinypy_sljit_alloc(size_t size, void* allocator_data) {
    return allocator_data != NULL ? FrontendArena__alloc((FrontendArena*)allocator_data, size)
                                  : malloc(size);
}

void tinypy_sljit_free(void* ptr, void* allocator_data) {
    if(allocator_data == NULL) free(ptr);
}

#if !defined(TINYPY_ENABLE_JIT) || !TINYPY_ENABLE_JIT
#error "native.c must be compiled only when TINYPY_ENABLE_JIT=1"
#endif

#if UINTPTR_MAX != UINT64_MAX
#error "The initial native JIT requires a 64-bit target"
#endif

_Static_assert(sizeof(py_TValue) % sizeof(uint64_t) == 0,
               "py_TValue must be word-sized for native value copies");
_Static_assert(sizeof(sljit_sw) == sizeof(void*), "Unexpected SLJIT word size");
_Static_assert(sizeof(py_i64) == sizeof(sljit_sw), "Native int arithmetic needs 64-bit words");

#define TINYJIT_MAX_CODE 4096
#define TINYJIT_MAX_REGS 256
#define TINYJIT_LIR_MAX_ISLAND 64
#define TINYJIT_LIR_GPRS 8
#define TINYJIT_LIR_RESERVED_GPRS 2
/*
 * Float registers the allocator colors (FR0/FR1 stay emitter temporaries):
 * every caller-saved one the target has, up to 22 (AArch64) or 14 (x86-64
 * System V), else 6 (Windows x64 has 5 and would save the rest at every
 * entry). nbody's pair loop keeps 16 float values live at its `pow`: with
 * 12 usable registers it spilled 34 times per iteration, with 20 none.
 */
#if SLJIT_NUMBER_OF_SCRATCH_FLOAT_REGISTERS >= 22
#define TINYJIT_LIR_FPRS 22 /* AArch64: d0-d7, d16-d29 */
#elif SLJIT_NUMBER_OF_SCRATCH_FLOAT_REGISTERS >= 14
#define TINYJIT_LIR_FPRS 14 /* x86-64 System V: 15 caller-saved XMMs */
#else
#define TINYJIT_LIR_FPRS 6
#endif
#define TINYJIT_LIR_RESERVED_FPRS 2
/*
 * Callee-saved float registers (FS0..) for float values live across a call:
 * the allocator and emitter support them (JIT_PHYS_FPR_SAVED, lir_phys_reg,
 * lir_fsaved_count), but they are off. Measured 2026-12-22 on an Apple M
 * core: nbody's pair loop went from 28 to 11 spill operations and ran at the
 * same speed, while float_divmod (two helper calls per iteration, three
 * values in d8-d11 across them) ran 20% slower than with the values in
 * stack slots. Worth a retest on x86-64 Windows (10 callee-saved XMMs) or
 * after the cause is understood.
 */
#define TINYJIT_LIR_FSAVED 0
/*
 * Callee-saved GPRs the allocator may use after S0-S2: as many as the target
 * has beside the scratch registers (2 on x86-64, 7 on AArch64). Values live
 * across a call anywhere in a loop, even a cold one, may only use these, and
 * the rest go to stack slots; a loop value carried through a stack slot runs
 * at two speeds on Apple cores (store-to-load renaming is predicted, and a
 * rare call can make the predictor drop it for a long stretch). The entry
 * saves only the ones an island uses.
 */
#define TINYJIT_LIR_EXTRA_SAVED_FIT (SLJIT_NUMBER_OF_REGISTERS - TINYJIT_LIR_GPRS - 3)
#define TINYJIT_LIR_EXTRA_SAVED                                                            \
    (SLJIT_NUMBER_OF_SAVED_REGISTERS - 3 < TINYJIT_LIR_EXTRA_SAVED_FIT                     \
         ? SLJIT_NUMBER_OF_SAVED_REGISTERS - 3                                             \
         : TINYJIT_LIR_EXTRA_SAVED_FIT)
#define TINYJIT_RESUME_BASE 8192
#define TINYJIT_ERROR_BASE 16384
#define TINYJIT_RETURN_NONE 256
#define TINYJIT_NOT_ENTERED (-1)
#define TINYJIT_LOOP_FUEL 32768
/* The fuel's register after the entry (S2 brings the entry PC until then);
 * every return writes it back to TinyJitRun::fuel. */
#define TINYJIT_FUEL SLJIT_S2
/* ADD_I64/SUB_I64 immediate: the operation cannot overflow (a range's count of
 * values left, a sequence index, a pointer), so no overflow check exits. */
#define TINYJIT_INT_WRAPS JIT_IMM_INT_WRAPS
#define TINYJIT_FUTILE_LIMIT 32
#define TINYJIT_CACHE_LIMIT_BYTES ((size_t)32 * 1024 * 1024)
#define TINYJIT_MAX_INLINED 32
/* Distinct module globals one region reads or writes in place. */
#define TINYJIT_REGION_MAX_GLOBALS 16
/* Instance fields read and constructions made by one region, and the
 * arguments of one construction. */
#define TINYJIT_REGION_MAX_FIELDS 32
#define TINYJIT_REGION_MAX_CONSTRUCTS 16
#define TINYJIT_REGION_MAX_ARGS 8
/* run->construct_args: one construction's arguments, or every field of the
 * virtual objects an exit materializes. */
#define TINYJIT_REGION_SCRATCH 32
#define TINYJIT_REGION_MAX_VPLANS 16
#define TINYJIT_VIRTUAL_FIELDS 8
#define TINYJIT_MAX_VPLANS 48
/* GUARDED_REG immediate of a type_version check (canonical methods assumed). */
#define TINYJIT_VERSION_CHECK 0x10002u
#define TINYJIT_EFFECT_SITE UINT64_C(0x544a495445464654)
#define TINYJIT_TRUTH_SITE UINT64_C(0x544a495454525448)
#define TINYJIT_INLINE_SITE UINT64_C(0x544a4954494e4c4e)
#define TINYJIT_MIR_INLINE_REGS 16
#define TINYJIT_INLINE_OBJECTS 4
/* Value slots holding one inline object's raw state (three words) after a
 * resumed callee frame. */
#define TINYJIT_INLINE_OBJECT_SLOTS ((3 * sizeof(int64_t) + sizeof(py_TValue) - 1) / sizeof(py_TValue))
#define RUN_FIELD(field) ((sljit_sw)offsetof(TinyJitRun, field))
#define RUN_MASK(index) (RUN_FIELD(masks) + (sljit_sw)(index) * (sljit_sw)sizeof(sljit_sw))
#define IC_FIELD(field) ((sljit_sw)offsetof(RegInlineCache, field))

static double SLJIT_FUNC tinyjit_float_floor(double a, double b);
static double SLJIT_FUNC tinyjit_float_mod(double a, double b);
static double SLJIT_FUNC tinyjit_float_pow(double a, double b);

/*
 * Per-entry state shared with native code through SLJIT_S1. The inline caches
 * are read live, so whatever the interpreter fills in is used by native code
 * immediately (shared caches). `caches` and `type_version` can change while a
 * helper runs Python code, so the helper wrappers refresh them.
 */
typedef struct TinyJitRun {
    sljit_sw fuel;              /* backedges left before returning to the interpreter */
    RegInlineCache* caches;     /* RegCode::inline_caches.data (moves when caches are added) */
    uint64_t type_version;      /* VM::type_version (refreshed after helper calls) */
    NameDict* globals;          /* the frame's module namespace, or NULL */
    NameDict* builtins;         /* builtins namespace, or NULL */
    sljit_sw has_closure;       /* the frame's function has a closure (LOAD_NONLOCAL) */
    VM* vm;                     /* helper-call context */
    py_Frame* frame;
    RegCode* code;
    sljit_sw helper_calls;      /* helper calls completed during this entry */
    /*
     * Scalar replacement (escape.h). masks[i] is virtual object i's alias mask:
     * bit b set means register alias_regs[b] names it. A non-zero mask means the
     * object exists only as its slots in `vsave`.
     */
    sljit_sw masks[JIT_EA_MAX_VIRTUALS];
    py_TValue* vsave;
    const struct TinyJitCode* compiled;
    py_JitRoots roots;
    /* Module-global slots of the active region (JIT_OP_GLOBAL_SLOT), resolved
     * on every entry into it. */
    NameDict_KV* global_slots[TINYJIT_REGION_MAX_GLOBALS];
    /* Arguments of the construction a region is making (JIT_OP_CONSTRUCT). */
    py_TValue construct_args[TINYJIT_REGION_MAX_ARGS];
    /* Fields of the virtual objects a region materializes: the VM's area (a
     * build runs no Python code, so activations never share it at once). */
    py_TValue* scratch;
} TinyJitRun;

/* Leave native code with `value` (a register index, TINYJIT_RETURN_NONE or a
 * resume/error code), the fuel written back first (see TINYJIT_FUEL). */
static void emit_native_return(struct sljit_compiler* c, sljit_sw value) {
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_MEM1(SLJIT_S1), RUN_FIELD(fuel), TINYJIT_FUEL, 0);
    sljit_emit_return(c, SLJIT_MOV, SLJIT_IMM, value);
}

/*
 * A region's virtual object of a class: built as its __init__ would leave it
 * (fields in first-store order, which gives `shape`), from field values. A
 * list or tuple (no shape) holds its items as the fields, in order.
 */
typedef struct TinyVirtualPlan {
    py_Type type;
    uint8_t nfields;
    Shape* shape;
    py_Name names[TINYJIT_VIRTUAL_FIELDS];
    uint16_t slots[TINYJIT_VIRTUAL_FIELDS];
} TinyVirtualPlan;

/*
 * What a region's ops refer to by index, for the emitter. Shapes and types
 * are compared as compile-time constants (shapes live as long as their type,
 * as for numeric factories).
 */
typedef struct TinyRegionGlobal {
    NameDict* dict;   /* the namespace seen at compile time */
    py_Name name;
    FuncDecl* decl;   /* a function whose calls are inlined (checked on entry) */
    py_Type klass;    /* a class whose instances are constructed (checked on entry) */
} TinyRegionGlobal;

typedef struct TinyRegionField {
    py_Type type;
    uint16_t slot;
    Shape* shape;
    uint64_t version;
} TinyRegionField;

typedef struct TinyRegionConstruct {
    py_Type type;
    uint8_t argc;
    uint8_t dst;                                /* the register receiving the instance */
    uint8_t copy[TINYJIT_REGION_MAX_ARGS];      /* argument copied from this register, or 0xFF: an operand */
} TinyRegionConstruct;

typedef struct TinyRegionData {
    TinyRegionGlobal globals[TINYJIT_REGION_MAX_GLOBALS];
    TinyRegionField fields[TINYJIT_REGION_MAX_FIELDS];
    TinyRegionConstruct constructs[TINYJIT_REGION_MAX_CONSTRUCTS];
    TinyVirtualPlan vplans[TINYJIT_REGION_MAX_VPLANS];
    uint32_t field_count, construct_count, vplan_count;
    bool allocates;
} TinyRegionData;

/* S0 = RegVM registers, S1 = TinyJitRun*, S2 = entry PC. */
typedef sljit_sw (*TinyJitEntry)(py_TValue* values, TinyJitRun* run, sljit_sw start_pc);

/* A bounded, effect-free field arithmetic prefix followed by construction.
 * These plans are independent of class/function names and retain no objects. */
#define TINYJIT_FACTORY_FIELDS 16
#define TINYJIT_FACTORY_OPS 8
typedef struct TinyFactoryField {
    Shape* shape;
    py_Name name;
    py_Type type;
    uint16_t slot;
    uint8_t argument;
} TinyFactoryField;
typedef struct TinyFactoryOp {
    uint8_t lhs, rhs;
    bool subtract;
} TinyFactoryOp;
typedef struct TinyFactoryPlan {
    uint64_t version;
    py_Name global;
    py_Type type;
    uint8_t field_count, op_count, argc;
    TinyFactoryField fields[TINYJIT_FACTORY_FIELDS];
    TinyFactoryOp ops[TINYJIT_FACTORY_OPS];
    uint8_t outputs[JIT_EA_MAX_COMPONENTS];
} TinyFactoryPlan;

/*
 * A module global read by inlined code, revalidated whenever an inlined call
 * fails a check (the original call runs the interpreter's cache logic): the
 * slot holding `name` (globals), or the namespace version at which `name`
 * was absent from it (builtins). Machine code reads these fields live.
 */
#define TINYJIT_MAX_GLOBAL_CELLS 48

typedef struct TinyGlobalCell {
    NameDict* dict;
    py_Name name;
    sljit_sw index;
    uint64_t version;
    bool builtin;
} TinyGlobalCell;

typedef struct TinyJitCode {
    const RegCode* regcode;
    const CodeObject* source;
    void* executable;
    TinyJitEntry entry;
    JitScalarCode* scalar;
    JitEaVirtual* constructor;
    TinyFactoryPlan* factory;
    Shape* constructor_shape;
    uint64_t constructor_version;
    size_t executable_bytes;
    uint64_t signature;
    uint8_t* valid_entry_pc;
    uint8_t* futile; /* consecutive entries at a PC that did no native work */
    uint32_t lir_islands;
    uint32_t lir_instructions;
    uint32_t colored_vregs;
    uint32_t spilled_vregs;
    uint32_t side_exit_sites;
    uint32_t shared_ic_sites;
    uint32_t helper_call_sites;
    uint32_t virtual_sites;
    /*
     * Native activations of this code on the C stack. A helper call can run
     * Python code that requests compilation or evicts old code; executable
     * memory that an outer activation will return into must stay alive.
     */
    uint32_t active;
    /*
     * Helper steps run by this code. Native code does not profile, so a loop
     * compiled before its sites saw types keeps calling helpers; the helpers
     * now record the types and, once enough steps show the cost is real, the
     * next entry recompiles the function with that profile (once).
     */
    uint32_t helper_steps;
    uint32_t typed_sites;  /* sites the profile typed at compile time (typed_site_count) */
    uint8_t reprofiled;    /* this code is already the recompilation */
    uint8_t reprofile_due; /* recompile before the next entry */
    /* Scalar-replaced allocations and the type_version each object virtual was
     * last validated at (read by native code). */
    JitEaResult ea;
    uint64_t validated[JIT_EA_MAX_VIRTUALS];
    /* Callees inlined at call sites (guarded by identity); referenced while this code lives. */
    FuncDecl* inlined[TINYJIT_MAX_INLINED];
    uint32_t inlined_count;
    TinyGlobalCell cells[TINYJIT_MAX_GLOBAL_CELLS];
    uint32_t cell_count;
    /* Virtual objects its regions materialize (read by tinyjit_region_materialize;
     * allocated with the first). */
    TinyVirtualPlan* vplans;
    uint32_t vplan_count;
    struct TinyJitCode* next;
} TinyJitCode;

/* Compilation time per phase (TINYPY_JIT_STATS), nanoseconds. */
enum {
    PHASE_TOTAL = 0, PHASE_ESCAPE, PHASE_ISLANDS, PHASE_OPTIMIZE, PHASE_LOWER, PHASE_REGALLOC,
    PHASE_EMIT, PHASE_INLINE, PHASE_GENERATE, PHASE__COUNT
};
static int64_t tinyjit_phase_ns[PHASE__COUNT];
static bool region_divmod_magic(JitRegion* region);

/*
 * The optimizer may clone resume states (LICM: a hoisted guard exits through
 * the header's state with entry-side values). Clones share the builder's
 * per-state register descriptors with their source: give them its offset.
 */
static void exit_offsets_extend(const JitRegion* region, FrontendArena* arena, c11_vector* exit_offset) {
    while(exit_offset->length < region->states.length) {
        const JitState* state = c11__at(JitState, &region->states, exit_offset->length);
        uint32_t offset = 0;
        if(state->clone_of != JIT_INVALID_STATE && state->clone_of < (JitStateId)exit_offset->length)
            offset = c11__getitem(uint32_t, exit_offset, (int)state->clone_of);
        FrontendArena__push(uint32_t, arena, exit_offset, offset);
    }
}

static bool optimize_mir(JitRegion* region, char* reason, uint32_t reason_size) {
    const int64_t t0 = time_monotonic_ns();
    bool ok = jit_optimizer_run_default(region, reason, reason_size);
    if(ok && region_divmod_magic(region)) {
        /* The multipliers are plain constants: hoisted like any other, then
         * copies that met in a preheader merged, the leftovers dropped. */
        (void)jit_opt_licm(region);
        (void)jit_opt_gvn(region);
        (void)jit_opt_dce(region);
        ok = jit_region_verify(region, reason, reason_size);
    }
    tinyjit_phase_ns[PHASE_OPTIMIZE] += time_monotonic_ns() - t0;
    return ok;
}

static bool lower_mir(JitRegion* region, JitLirFunction* lir, JitBackendError* error) {
    const int64_t t0 = time_monotonic_ns();
    JitBackendOptions options;
    jit_backend_options_init(&options);
    options.tvalue_size = (uint32_t)sizeof(py_TValue);
    options.use_scratch = true;
    const bool ok = jit_lower_mir_to_lir(region, &options, lir, NULL, error);
    tinyjit_phase_ns[PHASE_LOWER] += time_monotonic_ns() - t0;
    return ok;
}

static void SLJIT_FUNC tinyjit_refresh_cells(TinyJitCode* code) {
    for(uint32_t i = 0; i < code->cell_count; i++) {
        TinyGlobalCell* cell = &code->cells[i];
        const int index = NameDict__find_index(cell->dict, cell->name);
        if(cell->builtin) {
            if(index < 0) cell->version = cell->dict->version;
        } else if(index >= 0) {
            cell->index = index;
        }
    }
}

typedef struct TinyJitContext {
    TinyJitCode* code;
    TinyJitCode* last; /* most recently entered code: hot loops hit this cache */
    uint64_t compiled;
    uint64_t compile_requests; /* attempts, failed ones included */
    uint64_t entered;
    uint64_t completed;
    uint64_t scalar_returns;
    uint64_t factory_returns;
    uint64_t virtual_factory_returns;
    uint64_t resumed;
    uint64_t disabled_entries;
    size_t generated_bytes;
    uint64_t lir_islands;
    uint64_t lir_instructions;
    uint64_t colored_vregs;
    uint64_t spilled_vregs;
    uint64_t side_exit_sites;
    uint64_t shared_ic_sites;
    uint64_t helper_call_sites;
    uint64_t helper_errors;
    uint64_t released; /* code dropped because its function died */
    uint64_t reprofiled; /* functions recompiled with a helper-recorded type profile */
    uint64_t virtual_sites;   /* allocations compiled as scalar-replaced objects */
    uint64_t materialized;    /* virtual objects created for real (deopt/force) */
    uint64_t resumed_at[RBC__COUNT]; /* resumes by the opcode resumed at (TINYPY_JIT_STATS) */
    py_TValue scratch[TINYJIT_REGION_SCRATCH]; /* TinyJitRun::scratch */
} TinyJitContext;

typedef enum TinyJitTarget {
    TINYJIT_TARGET_BLOCK = 0, /* native code of that PC */
    TINYJIT_TARGET_RESUME,    /* return to the interpreter at that PC */
    TINYJIT_TARGET_ERROR,     /* a helper raised at that PC */
    TINYJIT_TARGET_SLOW,      /* IC miss: the helper slow path of that PC */
} TinyJitTarget;

typedef struct TinyJitFixup {
    struct sljit_jump* jump;
    int pc;
    uint8_t target;
} TinyJitFixup;

/* A growable list of pending jumps that share one destination. */
typedef struct TinyJumpList {
    FrontendArena* arena;
    struct sljit_jump** items;
    uint32_t count;
    uint32_t capacity;
} TinyJumpList;

/* A jump to a block of the region being emitted. */
typedef struct TinyBlockJump {
    struct sljit_jump* jump;
    uint32_t block;
} TinyBlockJump;

/* Undoing an add / subtract whose result took its first operand's register
 * (JIT_LIR_FLAG_RESTORABLE): reg = reg op src, before the state is written. */
typedef struct TinyExitRestore {
    sljit_s32 op; /* SLJIT_SUB or SLJIT_ADD; 0: nothing to undo */
    sljit_s32 reg, src;
    sljit_sw srcw;
} TinyExitRestore;

typedef struct TinyJitEmitter {
    FrontendArena* arena;
    struct sljit_compiler* compiler;
    struct sljit_label** blocks;
    struct sljit_label** resume;
    struct sljit_label** error; /* only for helper-call PCs */
    struct sljit_label** slow;  /* only for cached ops with a native fast path */
    const JitEaResult* ea;
    const struct TinyJitCode* target; /* the code being built (for absolute addresses) */
    uint8_t* materialize;       /* per PC: the resume exit must materialize objects */
    TinyJitFixup* fixes;
    size_t fix_count;
    size_t fix_capacity;
    /* Jumps a fused emitter binds to its own fallback label (local_miss). */
    struct sljit_jump* local_miss[32];
    int local_miss_count;
    int code_length;
    bool failed;
    const RegCode* code;
    const uint8_t* kind; /* TinyJitSiteKind per PC */
    const bool* entry;   /* block starts (branch targets, loop headers) */
    const uint8_t* covered; /* PCs emitted inside an island/region other than its first */
    /*
     * Non-NULL while emitting code whose speculation failures must not resume
     * the interpreter at the current PC directly: an inlined callee (failures
     * run the original call) or an island instruction with deferred register
     * writes (failures first flush them). emit_guard_exit() routes there.
     */
    TinyJumpList* guard_sink;
    /* Island exits that write deferred registers (emitted after the body). */
    TinyJumpList island_exits; /* guard jumps of the island instruction being emitted */
    int last_lir_op;           /* LIR opcode being emitted (diagnostics) */
    TinyBlockJump* block_jumps; /* region-internal jumps awaiting their block labels */
    uint32_t block_jump_count;
    uint32_t block_jump_capacity;
    struct TinyExitStub* stubs;
    uint32_t stub_count;
    uint32_t stub_capacity;
    /* Native-frame scratch area for inlined callees (SP-relative). */
    sljit_sw inline_stack_base;
    uint32_t inline_stack_size;
    /* Region blocks up to this one were emitted with the compare chain of an
     * earlier block (emit_compare_chain): nothing of their own. */
    int chain_end;
    /* What the exit stub of the instruction being emitted undoes first. */
    TinyExitRestore exit_restore;
} TinyJitEmitter;

/* An island (straight-line) or region (multi-block) with its own SSA LIR and RA. */
typedef struct TinyJitIsland {
    FrontendArena* arena;
    int first_pc;
    int last_pc;
    JitLirFunction lir;
    JitRegAllocStats stats;
    uint32_t physical_vregs;
    /*
     * Deferred register writes. For resume state s, exit_regs[exit_offset[s] + i]
     * is (kind << 8) | register for the state's i-th local value (kind 0 int,
     * 1 bool, 2 float); the guard's exit stub writes them before resuming.
     */
    uint32_t* exit_regs;
    uint32_t* exit_offset;
    uint32_t deferred_writes; /* register writes that never reach memory on the fast path */
    uint32_t virtual_objects; /* allocations a region keeps virtual */
    /* Regions: member[pc - first_pc] is set for the PCs this region emits (the
     * rest of the range are holes emitted as ordinary code; NULL: every PC),
     * and entry_pcs[k] enters at LIR block entry_blocks[k] (side entries). */
    uint8_t* member;
    int* entry_pcs;
    uint32_t* entry_blocks;
    uint32_t entry_count;
    FuncDecl** inline_decls; /* indexed by PC relative to first_pc */
    struct TinyRegionData* region; /* regions: globals, fields and constructions their ops index */
    bool hole_island;
} TinyJitIsland;

/* An out-of-line island exit: write the guard's deferred registers, then resume. */
typedef struct TinyExitStub {
    const TinyJitIsland* island;
    JitLirStateId state;
    int pc;
    TinyJumpList jumps;
    TinyExitRestore restore;
} TinyExitStub;

/* ------------------------------------------------------------------------ */
/* Diagnostics: TINYPY_JIT_TRACE=1 explains every compile decision.          */
/* ------------------------------------------------------------------------ */

static bool jit_trace_enabled(void) {
    static int cached = -1;
    if(cached < 0) {
        const char* value = getenv("TINYPY_JIT_TRACE");
        cached = value != NULL && value[0] != '\0' && strcmp(value, "0") != 0;
    }
    return cached != 0;
}

static void jit_trace(const FuncDecl* decl, const char* fmt, ...) {
    if(!jit_trace_enabled()) return;
    va_list args;
    va_start(args, fmt);
    fprintf(stderr, "[TinyPy JIT] %s: ", decl != NULL && decl->code.name != NULL
                                            ? decl->code.name->data : "?");
    vfprintf(stderr, fmt, args);
    fputc('\n', stderr);
    va_end(args);
}

/* ------------------------------------------------------------------------ */
/* Opcode classification                                                     */
/* ------------------------------------------------------------------------ */

static bool is_arith_i8(RegOpcode op) {
    return op == RBC_ADD_I8 || op == RBC_SUB_I8 || op == RBC_MUL_I8 ||
           op == RBC_ADD_I8_COMMIT || op == RBC_SUB_I8_COMMIT || op == RBC_MUL_I8_COMMIT;
}

static bool is_compare_i8(RegOpcode op) {
    return op >= RBC_CMP_LT_I8 && op <= RBC_CMP_GE_I8;
}

static bool is_compare_binary(RegOpcode op) {
    return (op >= RBC_CMP_LT && op <= RBC_CMP_GE) ||
           (op >= RBC_CMP_LT_INT && op <= RBC_CMP_GE_INT) ||
           (op >= RBC_CMP_LT_NUM && op <= RBC_CMP_GE_NUM);
}

static bool is_compare(RegOpcode op) {
    return is_compare_binary(op) || is_compare_i8(op);
}

/* Integer operations lowered into LIR islands (comparisons excluded). */
static JitLirOpcode int_binary_lir(RegOpcode op) {
    switch(op) {
        case RBC_ADD: case RBC_ADD_INT: case RBC_ADD_NUM: case RBC_ADD_I8: case RBC_ADD_I8_COMMIT: return JIT_LIR_ADD_I64;
        case RBC_SUB: case RBC_SUB_INT: case RBC_SUB_NUM: case RBC_SUB_I8: case RBC_SUB_I8_COMMIT: return JIT_LIR_SUB_I64;
        case RBC_MUL: case RBC_MUL_INT: case RBC_MUL_NUM: case RBC_MUL_I8: case RBC_MUL_I8_COMMIT: return JIT_LIR_MUL_I64;
        case RBC_FLOORDIV: return JIT_LIR_DIV_I64;
        case RBC_MOD: return JIT_LIR_MOD_I64;
        case RBC_BITAND: return JIT_LIR_AND_I64;
        case RBC_BITOR: return JIT_LIR_OR_I64;
        case RBC_BITXOR: return JIT_LIR_XOR_I64;
        case RBC_LSHIFT: return JIT_LIR_SHL_I64;
        case RBC_RSHIFT: return JIT_LIR_SHR_I64;
        default: return JIT_LIR__COUNT;
    }
}

static bool is_island_op(RegOpcode op) {
    return int_binary_lir(op) != JIT_LIR__COUNT || is_compare(op);
}

static bool is_subscript_arithmetic(RegOpcode op) {
    return (op >= RBC_ADD && op <= RBC_MATMUL) ||
           (op >= RBC_ADD_INT && op <= RBC_MUL_NUM) || is_arith_i8(op);
}

static bool is_range_iteration(RegOpcode op) {
    return op == RBC_FOR_ITER || op == RBC_FOR_RANGE;
}

/* Container iteration: a RegVM helper advances the iterator, native code branches. */
static bool is_iter_helper_op(RegOpcode op) {
    switch(op) {
        case RBC_FOR_LIST: case RBC_FOR_TUPLE: case RBC_FOR_DICT: case RBC_FOR_DICT_UNPACK: case RBC_FOR_UNPACK: case RBC_FOR_STR:
        case RBC_FOR_GENERATOR: case RBC_FOR_ARRAY2D:
            return true;
        default: return false;
    }
}

/* Opcodes executed by calling back into the RegVM without leaving native code. */
static bool is_helper_op(RegOpcode op) {
    switch(op) {
        case RBC_CALL: case RBC_CALL_IC:
        case RBC_POW: case RBC_MATMUL: case RBC_INVERT: case RBC_UNPACK_EX:
        case RBC_MATCH_PATTERN:
        case RBC_LOAD_SUBSCR: case RBC_LOAD_SUBSCR_OP: case RBC_LOAD_SUBSCR_BRANCH:
        case RBC_STORE_SUBSCR: case RBC_UNPACK_SEQUENCE:
        case RBC_BUILD_TUPLE: case RBC_BUILD_LIST:
        case RBC_IS: case RBC_IS_NOT: case RBC_CONTAINS: case RBC_NOT_CONTAINS:
        case RBC_GET_ITER: case RBC_BUILD_DICT: case RBC_DICT_ADD: case RBC_LIST_APPEND:
        case RBC_BUILD_STRING: case RBC_FORMAT_STRING: case RBC_DELETE_SUBSCR:
            return true;
        default: return is_iter_helper_op(op);
    }
}

/* Opcodes with a native implementation. Everything else is a side exit. */
static bool is_native_op(RegOpcode op) {
    if(is_island_op(op) || is_range_iteration(op) || is_helper_op(op)) return true;
    switch(op) {
        case RBC_NOP: case RBC_MOVE: case RBC_CHECK_BOUND: case RBC_NOT: case RBC_NEG:
        case RBC_LOAD_CONST: case RBC_LOAD_NONE: case RBC_LOAD_NIL:
        case RBC_LOAD_BOOL: case RBC_LOAD_I16:
        case RBC_JUMP: case RBC_JUMP_IF_FALSE: case RBC_JUMP_IF_TRUE:
        case RBC_JUMP_IF_TRUE_OR_POP: case RBC_JUMP_IF_FALSE_OR_POP:
        case RBC_CMP_BRANCH: case RBC_CMP_I8_BRANCH: case RBC_SUPER_DATA:
        case RBC_RETURN: case RBC_RETURN_NONE:
            return true;
        default: return false;
    }
}

/* Work that native code does faster than the interpreter (not just plumbing). */
static bool is_native_work(RegOpcode op) {
    return is_island_op(op) || is_range_iteration(op) ||
           op == RBC_CMP_BRANCH || op == RBC_CMP_I8_BRANCH || op == RBC_NEG;
}

/* Opcodes executed natively through the interpreter's own inline caches. */
static bool is_cached_op(RegOpcode op) {
    switch(op) {
        case RBC_LOAD_GLOBAL: case RBC_LOAD_GLOBAL_IC: case RBC_LOAD_GLOBAL_CALL_IC:
        case RBC_LOAD_NONLOCAL: case RBC_LOAD_NONLOCAL_IC: case RBC_LOAD_NONLOCAL_CALL_IC:
        case RBC_STORE_GLOBAL:
        case RBC_LOAD_ATTR: case RBC_LOAD_ATTR_IC: case RBC_LOAD_ATTR_OP_IC: case RBC_LOAD_ATTR_BRANCH_IC:
        case RBC_STORE_ATTR: case RBC_STORE_ATTR_IC:
        case RBC_LOAD_METHOD: case RBC_LOAD_METHOD_IC: case RBC_LOAD_METHOD_CALL_IC:
            return true;
        default: return false;
    }
}

/* How one PC is compiled, decided once per compilation from shared feedback. */
typedef enum TinyJitSiteKind {
    TINYJIT_SITE_EXIT = 0, /* side exit to the interpreter */
    TINYJIT_SITE_NATIVE,   /* emitted directly (cached ops: IC fast path + helper slow path) */
    TINYJIT_SITE_ISLAND,   /* part of an integer LIR island */
    TINYJIT_SITE_FLOAT_ISLAND, /* guarded numeric inputs, F64 arithmetic */
    TINYJIT_SITE_HELPER,   /* RegVM helper call, staying in native code */
    TINYJIT_SITE_VIRTUAL,  /* scalar-replaced allocation or one of its uses */
} TinyJitSiteKind;

static uint16_t site_cache_index(const RegCode* code, int pc) {
    if(pc < 0 || pc >= code->runtime_sites.length) return REG_IC_NONE;
    return c11__at(RegRuntimeSite, &code->runtime_sites, pc)->cache_index;
}

/*
 * The interpreter's quickening and type profile tell us what this site really
 * sees. Sites with float feedback get F64 islands; other non-int sites use
 * helpers rather than int guards that would deoptimize on every execution.
 */
static bool profile_expects_int(const RegCode* code, int pc, RegOpcode op) {
    if((op >= RBC_ADD_NUM && op <= RBC_MUL_NUM) || (op >= RBC_CMP_LT_NUM && op <= RBC_CMP_GE_NUM))
        return false; /* quickened for floats */
    const RegProfileSite* site = RegProfile__site(code, pc);
    if(site == NULL || site->types.first_count == 0) return true;
    uint32_t pair = 0;
    const uint32_t confidence = RegProfile__type_pair_confidence_16(&site->types, &pair);
    const uint32_t int_pair = (uint32_t)(uint16_t)tp_int | ((uint32_t)(uint16_t)tp_int << 16);
    return pair == int_pair || confidence < 0x8000u;
}

static JitLirOpcode float_binary_lir(RegOpcode op) {
    switch(op) {
        case RBC_ADD: case RBC_ADD_INT: case RBC_ADD_NUM: case RBC_ADD_I8: case RBC_ADD_I8_COMMIT: return JIT_LIR_ADD_F64;
        case RBC_SUB: case RBC_SUB_INT: case RBC_SUB_NUM: case RBC_SUB_I8: case RBC_SUB_I8_COMMIT: return JIT_LIR_SUB_F64;
        case RBC_MUL: case RBC_MUL_INT: case RBC_MUL_NUM: case RBC_MUL_I8: case RBC_MUL_I8_COMMIT: return JIT_LIR_MUL_F64;
        case RBC_TRUEDIV: return JIT_LIR_DIV_F64;
        default: return is_compare(op) ? JIT_LIR_CMP_F64 : JIT_LIR__COUNT;
    }
}

/* Specialize only observed exact numeric types; bool/subclasses use Python dispatch. */
static bool profile_float_inputs(const RegCode* code, int pc, RegOpcode op, py_Type types[2]) {
    if(float_binary_lir(op) == JIT_LIR__COUNT && op != RBC_FLOORDIV && op != RBC_MOD && op != RBC_POW)
        return false;
    const RegProfileSite* site = RegProfile__site(code, pc);
    uint32_t pair = 0;
    if(site == NULL || site->types.first_count == 0 ||
       RegProfile__type_pair_confidence_16(&site->types, &pair) < 0xC000u) return false;
    types[0] = (py_Type)(pair & 0xFFFFu);
    types[1] = (py_Type)(pair >> 16);
    return (types[0] == tp_float || types[0] == tp_int) &&
           (types[1] == tp_float || types[1] == tp_int) &&
           (types[0] == tp_float || types[1] == tp_float || op == RBC_TRUEDIV);
}

/* A cache the interpreter has allocated and that mostly hits. */
static bool profile_cache_usable(const RegCode* code, int pc) {
    if(site_cache_index(code, pc) == REG_IC_NONE) return false;
    const RegProfileSite* site = RegProfile__site(code, pc);
    return site == NULL || site->ic_misses <= site->ic_hits;
}

static py_Type region_neg_type(const RegCode* code, int pc);

static py_Type profile_unary_type(const RegCode* code, int pc) {
    const RegProfileSite* site = RegProfile__site(code, pc);
    uint32_t pair = 0;
    if(site == NULL || site->types.first_count == 0 ||
       RegProfile__type_pair_confidence_16(&site->types, &pair) < 0xC000u)
        return 0;
    const py_Type type = (py_Type)(pair & 0xFFFFu);
    return (uint16_t)type == (uint16_t)(pair >> 16) ? type : 0;
}

static bool is_identity_op(RegOpcode op) {
    return op == RBC_IS || op == RBC_IS_NOT;
}

static bool is_boolean_result(RegOpcode op) {
    return is_compare(op) || is_identity_op(op) || op == RBC_NOT;
}

static JitOpcode effect_site_opcode(RegOpcode op) {
    switch(op) {
        case RBC_LOAD_GLOBAL: case RBC_LOAD_GLOBAL_IC: case RBC_LOAD_GLOBAL_CALL_IC: return JIT_OP_LOAD_GLOBAL;
        case RBC_LOAD_NONLOCAL: case RBC_LOAD_NONLOCAL_IC: case RBC_LOAD_NONLOCAL_CALL_IC: return JIT_OP_LOAD_NONLOCAL;
        case RBC_STORE_GLOBAL: return JIT_OP_STORE_GLOBAL;
        case RBC_LOAD_SUBSCR: case RBC_LOAD_SUBSCR_OP: case RBC_LOAD_SUBSCR_BRANCH: return JIT_OP_LOAD_SUBSCR;
        case RBC_STORE_SUBSCR: case RBC_LIST_APPEND: case RBC_DICT_ADD:
            return JIT_OP_STORE_SUBSCR;
        case RBC_LOAD_ATTR: case RBC_LOAD_ATTR_IC: case RBC_LOAD_ATTR_OP_IC: case RBC_LOAD_ATTR_BRANCH_IC:
            return JIT_OP_LOAD_ATTR;
        case RBC_STORE_ATTR: case RBC_STORE_ATTR_IC: return JIT_OP_STORE_ATTR;
        case RBC_LOAD_METHOD: case RBC_LOAD_METHOD_IC: case RBC_LOAD_METHOD_CALL_IC: return JIT_OP_LOAD_METHOD;
        case RBC_CALL: case RBC_CALL_IC: return JIT_OP_CALL_HELPER;
        case RBC_FOR_DICT_UNPACK: case RBC_FOR_UNPACK: return JIT_OP_CALL_HELPER;
        default: return JIT_OP_NOP;
    }
}

static int global_update_end(const RegCode* code, int pc) {
    const RegBytecode load = c11__getitem(RegBytecode, &code->code, pc);
    const RegOpcode op = RBC_OP(load);
    if(op != RBC_LOAD_GLOBAL && op != RBC_LOAD_GLOBAL_IC &&
       op != RBC_LOAD_NONLOCAL && op != RBC_LOAD_NONLOCAL_IC) return -1;
    int arith_pc = pc + 1;
    while(arith_pc < code->code.length &&
          RBC_OP(c11__getitem(RegBytecode, &code->code, arith_pc)) == RBC_NOP)
        arith_pc++;
    if(arith_pc + 1 >= code->code.length) return -1;
    const RegBytecode arith = c11__getitem(RegBytecode, &code->code, arith_pc);
    const RegBytecode store = c11__getitem(RegBytecode, &code->code, arith_pc + 1);
    const RegOpcode arithmetic = RBC_OP(arith);
    if((arithmetic != RBC_ADD_I8 && arithmetic != RBC_SUB_I8 && arithmetic != RBC_MUL_I8) ||
       RBC_OP(store) != RBC_STORE_GLOBAL || RBC_BX(store) != RBC_BX(load) ||
       RBC_B(arith) != RBC_A(load) || RBC_A(store) != RBC_A(arith))
        return -1;
    return arith_pc + 1;
}

static bool island_effect_site(const RegCode* code, const uint8_t* kind,
                               const JitEaResult* ea, int pc) {
    if(ea->virtual_count != 0 || (ea->materialize != NULL && ea->materialize[pc]) ||
       (kind[pc] != TINYJIT_SITE_NATIVE && kind[pc] != TINYJIT_SITE_HELPER))
        return false;
    const RegOpcode op = RBC_OP(c11__getitem(RegBytecode, &code->code, pc));
    if(op == RBC_STORE_GLOBAL) {
        int start = pc - 2;
        while(start >= 0 && RBC_OP(c11__getitem(RegBytecode, &code->code, start)) == RBC_NOP) start--;
        if(start >= 0 && global_update_end(code, start) == pc) return false;
    }
    return effect_site_opcode(op) != JIT_OP_NOP;
}

/*
 * `lhs << rhs` (0 <= rhs < 64) fits in int64 only when lhs has more than
 * rhs leading sign bits: clz(lhs ^ (lhs >> 63)) > rhs. Otherwise Python's
 * result is a bigint, which the interpreter produces (intops.h). The jump
 * is taken when the shift would lose bits; `tmp` is a scratch register.
 */
static void emit_guard_exit(TinyJitEmitter* out, struct sljit_jump* jump, int pc);
static struct sljit_jump* emit_shl_fits_check(struct sljit_compiler* c, sljit_s32 lhs, sljit_sw lhsw,
                                              sljit_s32 rhs, sljit_sw rhsw, sljit_s32 tmp) {
    sljit_emit_op2(c, SLJIT_ASHR, tmp, 0, lhs, lhsw, SLJIT_IMM, 63);
    sljit_emit_op2(c, SLJIT_XOR, tmp, 0, tmp, 0, lhs, lhsw);
    sljit_emit_op1(c, SLJIT_CLZ, tmp, 0, tmp, 0);
    return sljit_emit_cmp(c, SLJIT_LESS_EQUAL, tmp, 0, rhs, rhsw);
}

static void emit_shl_fits_guard(TinyJitEmitter* out, sljit_s32 lhs, sljit_sw lhsw, sljit_s32 rhs, sljit_sw rhsw,
                                sljit_s32 tmp, int pc) {
    emit_guard_exit(out, emit_shl_fits_check(out->compiler, lhs, lhsw, rhs, rhsw, tmp), pc);
}

static TinyJitSiteKind classify_site(const RegCode* code, int pc, RegOpcode op) {
    py_Type numeric_types[2];
    if(op == RBC_NEG) {
        const py_Type type = region_neg_type(code, pc);
        if(type == tp_int) return TINYJIT_SITE_ISLAND;
        if(type == tp_float) return TINYJIT_SITE_FLOAT_ISLAND;
    }
    if(op == RBC_INVERT || op == RBC_NOT) {
        const py_Type type = profile_unary_type(code, pc);
        if(type == tp_int) return TINYJIT_SITE_ISLAND;
        if(op == RBC_NOT && type == tp_float) return TINYJIT_SITE_FLOAT_ISLAND;
    }
    if(is_identity_op(op)) {
        const py_Type type = profile_unary_type(code, pc);
        if(type == tp_int) return TINYJIT_SITE_ISLAND;
        if(type == tp_float) return TINYJIT_SITE_FLOAT_ISLAND;
    }
    if(profile_float_inputs(code, pc, op, numeric_types) &&
       ((op != RBC_FLOORDIV && op != RBC_MOD) || tinypy_number_divmod_native(op == RBC_MOD)) &&
       (op != RBC_POW || tinypy_number_pow_native()))
        return TINYJIT_SITE_FLOAT_ISLAND;
    if(op == RBC_TRUEDIV) return TINYJIT_SITE_HELPER;
    /* A subscript or unpack the interpreter never ran (a loop earlier in the
     * function got hot first) calls the helper, which profiles it: the
     * recompile with the profile (reprofile_code) then types it, in a region
     * when possible. Its native form would never record anything. */
    if(op == RBC_LOAD_SUBSCR || op == RBC_STORE_SUBSCR || op == RBC_UNPACK_SEQUENCE)
        return RegProfile__site(code, pc) != NULL ? TINYJIT_SITE_NATIVE : TINYJIT_SITE_HELPER;
    if(op == RBC_LOAD_SUBSCR_OP || op == RBC_LOAD_SUBSCR_BRANCH) return TINYJIT_SITE_NATIVE;
    if(op == RBC_INVERT || op == RBC_LIST_APPEND || op == RBC_DICT_ADD)
        return TINYJIT_SITE_NATIVE;
    if(is_island_op(op)) {
        /* Other operand types run the interpreter's generic operation in place. */
        if(profile_expects_int(code, pc, op)) return TINYJIT_SITE_ISLAND;
        return RegVM__jit_step_fn(op) != NULL ? TINYJIT_SITE_HELPER : TINYJIT_SITE_EXIT;
    }
    /*
     * A cached op gets the native IC fast path only when the interpreter has
     * allocated its cache (the index is baked into the code) and it mostly hits.
     * Otherwise, e.g. a site first reached after compilation, it still stays in
     * native code through the helper, which also fills the cache.
     */
    if(is_cached_op(op)) {
        return profile_cache_usable(code, pc) ? TINYJIT_SITE_NATIVE : TINYJIT_SITE_HELPER;
    }
    if(is_helper_op(op)) return TINYJIT_SITE_HELPER;
    return is_native_op(op) ? TINYJIT_SITE_NATIVE : TINYJIT_SITE_EXIT;
}

/*
 * PCs that call a RegVM helper (always, on an IC miss, or as the fallback of a
 * scalar-replaced use) and so need an error exit.
 */
/* Native ops whose slow path (non-int operands) calls into the interpreter. */
static bool has_generic_slow_path(RegOpcode op) {
    switch(op) {
        case RBC_CMP_BRANCH: case RBC_CMP_I8_BRANCH:
        case RBC_JUMP_IF_FALSE: case RBC_JUMP_IF_TRUE:
        case RBC_JUMP_IF_FALSE_OR_POP: case RBC_JUMP_IF_TRUE_OR_POP:
        case RBC_NOT: case RBC_NEG: case RBC_FLOORDIV: case RBC_MOD:
            return true;
        default: return false;
    }
}

static bool site_calls_helper(const RegCode* code, const uint8_t* kind, int pc) {
    const RegOpcode op = RBC_OP(c11__getitem(RegBytecode, &code->code, pc));
    return kind[pc] == TINYJIT_SITE_HELPER || kind[pc] == TINYJIT_SITE_VIRTUAL ||
           (kind[pc] == TINYJIT_SITE_NATIVE &&
            (is_cached_op(op) || is_helper_op(op) || has_generic_slow_path(op)));
}

static sljit_s32 compare_condition(RegOpcode op) {
    switch(op) {
        case RBC_CMP_LT: case RBC_CMP_LT_INT: case RBC_CMP_LT_NUM:
        case RBC_CMP_LT_I8: return SLJIT_SIG_LESS;
        case RBC_CMP_LE: case RBC_CMP_LE_INT: case RBC_CMP_LE_NUM:
        case RBC_CMP_LE_I8: return SLJIT_SIG_LESS_EQUAL;
        case RBC_CMP_EQ: case RBC_CMP_EQ_INT: case RBC_CMP_EQ_NUM:
        case RBC_CMP_EQ_I8: return SLJIT_EQUAL;
        case RBC_CMP_NE: case RBC_CMP_NE_INT: case RBC_CMP_NE_NUM:
        case RBC_CMP_NE_I8: return SLJIT_NOT_EQUAL;
        case RBC_CMP_GT: case RBC_CMP_GT_INT: case RBC_CMP_GT_NUM:
        case RBC_CMP_GT_I8: return SLJIT_SIG_GREATER;
        case RBC_CMP_GE: case RBC_CMP_GE_INT: case RBC_CMP_GE_NUM:
        case RBC_CMP_GE_I8: return SLJIT_SIG_GREATER_EQUAL;
        default: return -1;
    }
}

/* Explicit ordered conditions preserve NaN semantics, including negated branches. */
static sljit_s32 float_compare_condition(RegOpcode op) {
    switch(compare_condition(op)) {
        case SLJIT_SIG_LESS: return SLJIT_ORDERED_LESS;
        case SLJIT_SIG_LESS_EQUAL: return SLJIT_ORDERED_LESS_EQUAL;
        case SLJIT_EQUAL: return SLJIT_ORDERED_EQUAL;
        case SLJIT_NOT_EQUAL: return SLJIT_UNORDERED_OR_NOT_EQUAL;
        case SLJIT_SIG_GREATER: return SLJIT_ORDERED_GREATER;
        case SLJIT_SIG_GREATER_EQUAL: return SLJIT_ORDERED_GREATER_EQUAL;
        default: return -1;
    }
}

static sljit_s32 invert_condition(sljit_s32 condition) {
    switch(condition) {
        case SLJIT_EQUAL: return SLJIT_NOT_EQUAL;
        case SLJIT_NOT_EQUAL: return SLJIT_EQUAL;
        case SLJIT_SIG_LESS: return SLJIT_SIG_GREATER_EQUAL;
        case SLJIT_SIG_LESS_EQUAL: return SLJIT_SIG_GREATER;
        case SLJIT_SIG_GREATER: return SLJIT_SIG_LESS_EQUAL;
        case SLJIT_SIG_GREATER_EQUAL: return SLJIT_SIG_LESS;
        default: return -1;
    }
}

/* min/max of the ints in R0 (the first) and R1, into R0 without a branch
 * (CSEL): R1 replaces R0 only when strictly beyond it, so ties keep the
 * first argument as Python does. */
static void emit_select_int(struct sljit_compiler* c, bool is_max) {
    const sljit_s32 replace = is_max ? SLJIT_SIG_GREATER : SLJIT_SIG_LESS;
    sljit_emit_op2u(c, SLJIT_SUB | SLJIT_SET(replace), SLJIT_R1, 0, SLJIT_R0, 0);
    sljit_emit_select(c, replace, SLJIT_R0, SLJIT_R1, 0, SLJIT_R0);
}

/* The same for the floats in FR0 and FR1 (FCSEL): an unordered comparison
 * (a NaN) keeps the first, as Python's `>` / `<` are then false. */
static void emit_select_float(struct sljit_compiler* c, bool is_max) {
    const sljit_s32 replace = is_max ? SLJIT_ORDERED_GREATER : SLJIT_ORDERED_LESS;
    sljit_emit_fop1(c, SLJIT_CMP_F64 | SLJIT_SET(replace & 0xfe), SLJIT_FR1, 0, SLJIT_FR0, 0);
    sljit_emit_fselect(c, replace, SLJIT_FR0, SLJIT_FR1, 0, SLJIT_FR0);
}

/* dst = (lhs cond rhs) as 0 or 1, without a branch (a flag-setting compare
 * and CSET). `cond` as sljit_emit_cmp (integers) or sljit_emit_fcmp (floats)
 * take it; an immediate goes second, as they put it. */
static void emit_compare_flag(struct sljit_compiler* c, bool floating, sljit_s32 cond, sljit_s32 dst,
                              sljit_s32 lhs, sljit_sw lhsw, sljit_s32 rhs, sljit_sw rhsw) {
    if(floating) {
        sljit_emit_fop1(c, SLJIT_CMP_F64 | SLJIT_SET(cond & 0xfe), lhs, lhsw, rhs, rhsw);
    } else {
        if(lhs == SLJIT_IMM && rhs != SLJIT_IMM) {
            switch(cond) {
                case SLJIT_SIG_LESS: cond = SLJIT_SIG_GREATER; break;
                case SLJIT_SIG_LESS_EQUAL: cond = SLJIT_SIG_GREATER_EQUAL; break;
                case SLJIT_SIG_GREATER: cond = SLJIT_SIG_LESS; break;
                case SLJIT_SIG_GREATER_EQUAL: cond = SLJIT_SIG_LESS_EQUAL; break;
                default: break;
            }
            const sljit_s32 r = lhs;
            const sljit_sw rw = lhsw;
            lhs = rhs;
            lhsw = rhsw;
            rhs = r;
            rhsw = rw;
        }
        sljit_emit_op2u(c, SLJIT_SUB | (cond <= SLJIT_NOT_ZERO ? SLJIT_SET_Z : SLJIT_SET(cond & 0xfe)),
                        lhs, lhsw, rhs, rhsw);
    }
    sljit_emit_op_flags(c, SLJIT_MOV, dst, 0, cond);
}

static RegOpcode compare_from_code(unsigned code) {
    switch(code & REG_CMP_BRANCH_CODE_MASK) {
        case REG_CMP_LT: return RBC_CMP_LT;
        case REG_CMP_LE: return RBC_CMP_LE;
        case REG_CMP_EQ: return RBC_CMP_EQ;
        case REG_CMP_NE: return RBC_CMP_NE;
        case REG_CMP_GT: return RBC_CMP_GT;
        case REG_CMP_GE: return RBC_CMP_GE;
        default: return RBC_NOP;
    }
}

/* ------------------------------------------------------------------------ */
/* Emission helpers                                                          */
/* ------------------------------------------------------------------------ */

/* A hardware register has no stable meaning until after jit_regalloc_apply(). */
/* `src` from lir_source(): a general register other than the emitter's own R0/R1. */
static bool lir_is_gpr(sljit_s32 src) {
    return src > 0 && src < SLJIT_IMM && (src & SLJIT_MEM) == 0 && src != SLJIT_R0 && src != SLJIT_R1;
}

/* A float register of either bank (scratch FR or callee-saved FS). */
static bool preg_is_fpr(JitPhysReg preg) {
    return preg.bank == JIT_PHYS_FPR_SCRATCH || preg.bank == JIT_PHYS_FPR_SAVED;
}

static sljit_s32 lir_phys_reg(JitLirOperand operand) {
    if(operand.kind == JIT_LIR_OPERAND_PREG &&
       operand.as.preg.bank == JIT_PHYS_FPR_SCRATCH &&
       operand.as.preg.index >= TINYJIT_LIR_RESERVED_FPRS &&
       operand.as.preg.index < TINYJIT_LIR_FPRS) return SLJIT_FR(operand.as.preg.index);
    if(operand.kind == JIT_LIR_OPERAND_PREG && operand.as.preg.bank == JIT_PHYS_FPR_SAVED &&
       operand.as.preg.index < TINYJIT_LIR_FSAVED) return SLJIT_FS(operand.as.preg.index);
    /* S3, S4: values that live across calls (S0-S2 hold the frame state). */
    if(operand.kind == JIT_LIR_OPERAND_PREG && operand.as.preg.bank == JIT_PHYS_GPR_SAVED &&
       operand.as.preg.index >= 3 && operand.as.preg.index < 3 + TINYJIT_LIR_EXTRA_SAVED)
        return SLJIT_S(operand.as.preg.index);
    if(operand.kind != JIT_LIR_OPERAND_PREG ||
       operand.as.preg.bank != JIT_PHYS_GPR_SCRATCH ||
       operand.as.preg.index < TINYJIT_LIR_RESERVED_GPRS ||
       operand.as.preg.index >= TINYJIT_LIR_GPRS) return -1;
    return SLJIT_R(operand.as.preg.index);
}

/* How many callee-saved GPRs `lir` needs declared: S0-S2 plus every extra one
 * up to the highest the allocator gave a value (it takes the lowest first). */
static sljit_s32 lir_saved_count(const JitLirFunction* lir) {
    sljit_s32 count = 3;
    for(int b = 0; b < lir->blocks.length; b++) {
        const JitLirBlock* block = c11__at(JitLirBlock, &lir->blocks, b);
        for(int i = 0; i < block->insts.length; i++) {
            const JitLirInst* inst = c11__at(JitLirInst, &block->insts, i);
            if(inst->removed) continue;
            const JitLirOperand* operands[2] = {jit_lir_inst_defs(lir, inst), jit_lir_inst_uses(lir, inst)};
            const uint32_t counts[2] = {inst->defs.count, inst->uses.count};
            for(int side = 0; side < 2; side++) {
                for(uint32_t k = 0; k < counts[side]; k++) {
                    const JitLirOperand operand = operands[side][k];
                    if(operand.kind == JIT_LIR_OPERAND_PREG && operand.as.preg.bank == JIT_PHYS_GPR_SAVED &&
                       (sljit_s32)operand.as.preg.index >= count)
                        count = (sljit_s32)operand.as.preg.index + 1;
                }
            }
        }
    }
    return count;
}

/* How many callee-saved float registers `lir` needs declared (the allocator takes the lowest first). */
static sljit_s32 lir_fsaved_count(const JitLirFunction* lir) {
    sljit_s32 count = 0;
    for(int b = 0; b < lir->blocks.length; b++) {
        const JitLirBlock* block = c11__at(JitLirBlock, &lir->blocks, b);
        for(int i = 0; i < block->insts.length; i++) {
            const JitLirInst* inst = c11__at(JitLirInst, &block->insts, i);
            if(inst->removed) continue;
            const JitLirOperand* operands[2] = {jit_lir_inst_defs(lir, inst), jit_lir_inst_uses(lir, inst)};
            const uint32_t counts[2] = {inst->defs.count, inst->uses.count};
            for(int side = 0; side < 2; side++) {
                for(uint32_t k = 0; k < counts[side]; k++) {
                    const JitLirOperand operand = operands[side][k];
                    if(operand.kind == JIT_LIR_OPERAND_PREG && operand.as.preg.bank == JIT_PHYS_FPR_SAVED &&
                       (sljit_s32)operand.as.preg.index >= count)
                        count = (sljit_s32)operand.as.preg.index + 1;
                }
            }
        }
    }
    return count;
}

static sljit_sw field_offset(unsigned reg, size_t field) {
    return (sljit_sw)((size_t)reg * sizeof(py_TValue) + field);
}

static bool remember_target(TinyJitEmitter* out, struct sljit_jump* jump, int pc,
                            TinyJitTarget target) {
    if(jump == NULL || pc < 0 || pc >= out->code_length ||
       out->fix_count >= out->fix_capacity) {
        out->failed = true;
        return false;
    }
    TinyJitFixup* item = &out->fixes[out->fix_count++];
    item->jump = jump;
    item->pc = pc;
    item->target = (uint8_t)target;
    return true;
}

static bool remember(TinyJitEmitter* out, struct sljit_jump* jump, int pc, bool resume) {
    return remember_target(out, jump, pc, resume ? TINYJIT_TARGET_RESUME : TINYJIT_TARGET_BLOCK);
}

/* Resume the interpreter at pc with the (always precise) register state. */
static void emit_side_exit(TinyJitEmitter* out, int pc) {
    remember(out, sljit_emit_jump(out->compiler, SLJIT_JUMP), pc, true);
}

/* Grow a full arena list (count == old capacity) to `capacity` elements. */
static void* grow_scratch(FrontendArena* arena, const void* old, size_t count,
                          size_t capacity, size_t element_size) {
    if(capacity > SIZE_MAX / element_size) return NULL;
    return FrontendArena__realloc(arena, (void*)old, count * element_size, count * element_size,
                                  capacity * element_size);
}

static bool jump_list_push(TinyJumpList* list, struct sljit_jump* jump) {
    if(jump == NULL) return false;
    if(list->count == list->capacity) {
        if(list->capacity > UINT32_MAX / 2u) return false;
        uint32_t capacity = list->capacity == 0 ? 16u : list->capacity * 2u;
        struct sljit_jump** items;
        if(list->arena != NULL) {
            items = grow_scratch(list->arena, list->items, list->count, capacity, sizeof(*items));
        } else {
#if SIZE_MAX <= UINT32_MAX
            if((size_t)capacity > SIZE_MAX / sizeof(*items)) return false;
#endif
            items = realloc(list->items, (size_t)capacity * sizeof(*items));
        }
        if(items == NULL) return false;
        list->items = items;
        list->capacity = capacity;
    }
    list->items[list->count++] = jump;
    return true;
}

static void jump_list_free(TinyJumpList* list) {
    if(list->arena == NULL) free(list->items);
    memset(list, 0, sizeof(*list));
}

/* Bind every jump of `list` to `label` and empty it. */
static bool jump_list_bind(TinyJumpList* list, struct sljit_label* label) {
    if(label == NULL) return false;
    for(uint32_t i = 0; i < list->count; i++) sljit_set_label(list->items[i], label);
    list->count = 0;
    return true;
}

/* A failed speculation at pc: normally resume the interpreter there; while a
 * guard sink is installed (inlined callee, deferred island writes) the jump
 * is collected and bound by whoever installed the sink. */
static void emit_guard_exit(TinyJitEmitter* out, struct sljit_jump* jump, int pc) {
    if(out->guard_sink == NULL) {
        remember(out, jump, pc, true);
    } else if(!jump_list_push(out->guard_sink, jump)) {
        out->failed = true;
    }
}

/* log2(sizeof(py_TValue)): indexes scale to byte offsets by a shift (an
 * x86-64 IMUL by an immediate has three cycles of latency on the address
 * path), folded into the ADD of the base where the target can. */
#define TINYJIT_VALUE_SHIFT                                                                        \
    (sizeof(py_TValue) == 16 ? 4 : sizeof(py_TValue) == 32 ? 5 : sizeof(py_TValue) == 8 ? 3 : -1)

/* dst = base + index * sizeof(py_TValue): on AArch64 one ADD with a shifted
 * operand (x86-64: a shift and an ADD, LEA scales by 8 at most). */
static void emit_value_index(struct sljit_compiler* c, sljit_s32 dst, sljit_s32 base, sljit_sw basew,
                             sljit_s32 index, sljit_sw indexw) {
    if(TINYJIT_VALUE_SHIFT >= 0) {
        sljit_emit_op2_shift(c, SLJIT_ADD | SLJIT_SHL_IMM, dst, 0, base, basew, index, indexw,
                             (sljit_sw)TINYJIT_VALUE_SHIFT);
    } else {
        sljit_emit_op2(c, SLJIT_MUL, SLJIT_R1, 0, index, indexw, SLJIT_IMM, (sljit_sw)sizeof(py_TValue));
        sljit_emit_op2(c, SLJIT_ADD, dst, 0, base, basew, SLJIT_R1, 0);
    }
}

static void emit_copy_word(struct sljit_compiler* compiler, unsigned dst,
                           unsigned src, size_t offset) {
    sljit_emit_op1(compiler, SLJIT_MOV, SLJIT_R0, 0,
                   SLJIT_MEM1(SLJIT_S0), field_offset(src, offset));
    sljit_emit_op1(compiler, SLJIT_MOV, SLJIT_MEM1(SLJIT_S0),
                   field_offset(dst, offset), SLJIT_R0, 0);
}

static void emit_copy_value(struct sljit_compiler* compiler, unsigned dst, unsigned src) {
    if(dst == src) return;
    for(size_t i = 0; i < sizeof(py_TValue); i += sizeof(uint64_t)) {
        emit_copy_word(compiler, dst, src, i);
    }
}

static void emit_template(struct sljit_compiler* compiler, unsigned dst,
                          const py_TValue* value) {
    for(size_t i = 0; i < sizeof(py_TValue); i += sizeof(uint64_t)) {
        uint64_t word;
        memcpy(&word, (const unsigned char*)value + i, sizeof(word));
        sljit_emit_op1(compiler, SLJIT_MOV, SLJIT_MEM1(SLJIT_S0),
                       field_offset(dst, i), SLJIT_IMM, (sljit_sw)word);
    }
}

/* Same field writes as py_newint(): type, is_ptr and the payload. */
/*
 * The first word of a scalar py_TValue (type, is_ptr = false, padding and
 * extra = 0), written with one store: later 8-byte copies of the value then
 * forward from that store instead of stalling on several narrower ones.
 */
static sljit_sw scalar_header_word(py_Type type) {
    py_TValue value;
    memset(&value, 0, sizeof(value));
    value.type = type;
    uint64_t word;
    memcpy(&word, &value, sizeof(word));
    return (sljit_sw)word;
}

static void emit_store_int(struct sljit_compiler* compiler, unsigned dst,
                           sljit_s32 src, sljit_sw srcw) {
    _Static_assert(offsetof(py_TValue, type) == 0 && offsetof(py_TValue, _i64) == 8,
                   "py_TValue header layout");
    sljit_emit_op1(compiler, SLJIT_MOV, SLJIT_MEM1(SLJIT_S0), field_offset(dst, 0),
                   SLJIT_IMM, scalar_header_word(tp_int));
    sljit_emit_op1(compiler, SLJIT_MOV, SLJIT_MEM1(SLJIT_S0),
                   field_offset(dst, offsetof(py_TValue, _i64)), src, srcw);
}

/* Same field writes as py_newbool(). */
/* `src` holds 0 or 1 as a full word; the whole payload word is written (no partial store). */
static void emit_store_bool(struct sljit_compiler* compiler, unsigned dst,
                            sljit_s32 src, sljit_sw srcw) {
    sljit_emit_op1(compiler, SLJIT_MOV, SLJIT_MEM1(SLJIT_S0), field_offset(dst, 0),
                   SLJIT_IMM, scalar_header_word(tp_bool));
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    sljit_emit_op1(compiler, SLJIT_MOV_U8, SLJIT_MEM1(SLJIT_S0),
                   field_offset(dst, offsetof(py_TValue, _bool)), src, srcw);
#else
    sljit_emit_op1(compiler, SLJIT_MOV, SLJIT_MEM1(SLJIT_S0),
                   field_offset(dst, offsetof(py_TValue, _i64)), src, srcw);
#endif
}

static void emit_load_int(struct sljit_compiler* compiler, unsigned reg, sljit_s32 target) {
    sljit_emit_op1(compiler, SLJIT_MOV, target, 0, SLJIT_MEM1(SLJIT_S0),
                   field_offset(reg, offsetof(py_TValue, _i64)));
}

static void emit_guard_type(TinyJitEmitter* out, unsigned reg, py_Type type, int pc) {
    struct sljit_compiler* c = out->compiler;
    sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R2, 0, SLJIT_MEM1(SLJIT_S0),
                   field_offset(reg, offsetof(py_TValue, type)));
    remember(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL,
                                 SLJIT_R2, 0, SLJIT_IMM, type), pc, true);
}

static void emit_check_bound(TinyJitEmitter* out, unsigned reg, int pc) {
    struct sljit_compiler* c = out->compiler;
    sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R2, 0, SLJIT_MEM1(SLJIT_S0),
                   field_offset(reg, offsetof(py_TValue, type)));
    remember(out, sljit_emit_cmp(c, SLJIT_EQUAL,
                                 SLJIT_R2, 0, SLJIT_IMM, tp_nil), pc, true);
}

/* ------------------------------------------------------------------------ */
/* LIR islands                                                               */
/* ------------------------------------------------------------------------ */

/*
 * Model the unboxed dataflow of a numeric island in LIR. Results stay in SSA
 * values for later instructions; register writes are deferred, and an
 * overflow/type exit first performs the writes the interpreter can observe,
 * so RegVM resumes with precisely the state before the failing bytecode. No
 * GC can run inside an island, so GC-visible roots never depend on native regs.
 */
/*
 * A FLOORDIV/MOD that starts an island right after `LOAD_I16 rhs, d` (in the
 * same block, d >= 1) divides by a known constant: native code strength-reduces
 * it instead of issuing a hardware division.
 */
static bool island_const_divisor(const RegCode* code, const bool* entry, int first, int pc,
                                 RegOpcode op, unsigned rhs, int64_t* out) {
    if((op != RBC_FLOORDIV && op != RBC_MOD) || pc != first || first == 0 || entry[first])
        return false;
    const RegBytecode prev = c11__getitem(RegBytecode, &code->code, first - 1);
    if(RBC_OP(prev) != RBC_LOAD_I16 || RBC_A(prev) != rhs) return false;
    /* The payload word of a superinstruction is not an instruction. */
    if(first >= 2) {
        const RegOpcode before = RBC_OP(c11__getitem(RegBytecode, &code->code, first - 2));
        if(before == RBC_CMP_BRANCH || before == RBC_CMP_I8_BRANCH) return false;
    }
    const int64_t d = RBC_SBX(prev);
    if(d < 1) return false;
    *out = d;
    return true;
}

/* The active numeric path uses the shared MIR optimizer and MIR -> LIR backend.
 * Guarded inputs and register writes are explicit barriers. Arithmetic values
 * are SSA; a register write is emitted only where the interpreter could
 * observe it, and resume states describe the writes still pending at guards. */
static JitOpcode numeric_mir_opcode(RegOpcode op, bool floating) {
    if(op == RBC_NEG) return floating ? JIT_OP_NEG_F64 : JIT_OP_NEG_I64;
    if(op == RBC_INVERT && !floating) return JIT_OP_NOT_I64;
    if(op == RBC_NOT) return floating ? JIT_OP_EQ_F64 : JIT_OP_EQ_I64;
    if(op == RBC_IS) return floating ? JIT_OP_EQ_F64 : JIT_OP_EQ_I64;
    if(op == RBC_IS_NOT) return floating ? JIT_OP_NE_F64 : JIT_OP_NE_I64;
    if(floating && op == RBC_FLOORDIV) return JIT_OP_FLOORDIV_F64;
    if(floating && op == RBC_MOD) return JIT_OP_MOD_F64;
    if(floating && op == RBC_POW) return JIT_OP_POW_F64;
    if(is_compare(op)) {
        switch(compare_condition(op)) {
            case SLJIT_EQUAL: return floating ? JIT_OP_EQ_F64 : JIT_OP_EQ_I64;
            case SLJIT_NOT_EQUAL: return floating ? JIT_OP_NE_F64 : JIT_OP_NE_I64;
            case SLJIT_SIG_LESS: return floating ? JIT_OP_LT_F64 : JIT_OP_LT_I64;
            case SLJIT_SIG_LESS_EQUAL: return floating ? JIT_OP_LE_F64 : JIT_OP_LE_I64;
            case SLJIT_SIG_GREATER: return floating ? JIT_OP_GT_F64 : JIT_OP_GT_I64;
            case SLJIT_SIG_GREATER_EQUAL: return floating ? JIT_OP_GE_F64 : JIT_OP_GE_I64;
            default: return JIT_OP_NOP;
        }
    }
    JitLirOpcode lir_op = floating ? float_binary_lir(op) : int_binary_lir(op);
    switch(lir_op) {
#define MIR_OP(name) case JIT_LIR_##name: return JIT_OP_##name
        MIR_OP(ADD_I64); MIR_OP(SUB_I64); MIR_OP(MUL_I64);
        MIR_OP(DIV_I64); MIR_OP(MOD_I64); MIR_OP(AND_I64);
        MIR_OP(OR_I64); MIR_OP(XOR_I64); MIR_OP(SHL_I64); MIR_OP(SHR_I64);
        MIR_OP(ADD_F64); MIR_OP(SUB_F64); MIR_OP(MUL_F64); MIR_OP(DIV_F64);
#undef MIR_OP
        default: return JIT_OP_NOP;
    }
}

static void mir_store_register(JitBuilder* builder, JitValueId value, unsigned dst,
                               unsigned kind, unsigned copy_source) {
    JitImmediate flags = {.u32 = kind | (copy_source << 8)};
    jit_builder_emit(builder, JIT_OP_STORE_REG, jit_type_unknown(JIT_TYPE_VOID),
                     &value, 1, flags, dst);
}

static void divisor_magic(int64_t d, int64_t* magic, int* shift);

/*
 * AArch64 materializes a 64-bit multiplier in four instructions. Constant
 * `//` and `%` (divisor d >= 3, not a power of two) get a third operand, the
 * magic multiplier as a CONST_I64 that stays in a register (aux 2:
 * island_immediates leaves it alone), so that GVN shares it between
 * divisions and LICM lifts it out of loops. Elsewhere a 64-bit immediate is
 * one instruction and the operand is not added.
 */
static bool region_divmod_magic(JitRegion* region) {
#if defined(SLJIT_CONFIG_ARM_64) && SLJIT_CONFIG_ARM_64
    bool changed = false;
    for(int b = 0; b < region->blocks.length; b++) {
        JitBlock* block = jit_region_block(region, (JitBlockId)b);
        for(int i = 0; i < block->insts.length; i++) {
            const JitInstId id = c11__getitem(JitInstId, &block->insts, i);
            const JitInst* inst = jit_region_inst_const(region, id);
            if(inst->removed || (inst->op != JIT_OP_DIV_I64 && inst->op != JIT_OP_MOD_I64) ||
               inst->operands.count != 2 || inst->result == JIT_INVALID_VALUE)
                continue;
            const JitValueId* ops = jit_inst_operands(region, inst);
            const JitValueId lhs = ops[0], divisor = ops[1];
            const JitInstId ddef = jit_region_value_const(region, divisor)->def;
            if(ddef >= (JitInstId)region->insts.length) continue;
            const JitInst* dinst = jit_region_inst_const(region, ddef);
            if(dinst->removed || dinst->op != JIT_OP_CONST_I64) continue;
            const int64_t d = dinst->imm.i64;
            if(d < 3 || (d & (d - 1)) == 0) continue;
            int64_t magic;
            int shift;
            divisor_magic(d, &magic, &shift);
            const JitOpcode op = inst->op;
            const JitTypeInfo type = inst->type;
            const JitImmediate imm = inst->imm;
            const uint32_t aux = inst->aux;
            const JitStateId state = inst->resume_state;
            const JitSourceLocation source = inst->source;
            const JitValueId old = inst->result;
            /* The constant right before its division (any entry reaching the
             * division runs it); LICM hoists it when the loop allows. */
            JitBuilder builder;
            jit_builder_init(&builder, region, block->id);
            jit_builder_set_source(&builder, source.bytecode_ip, source.line);
            /* The builder appends: set the terminator aside meanwhile. */
            const JitInstId term = c11_vector__back(JitInstId, &block->insts);
            c11_vector__pop(&block->insts);
            const JitValueId mv = jit_builder_const_i64(&builder, magic);
            jit_region_inst(region, jit_region_value_const(region, mv)->def)->aux = 2u;
            const JitValueId operands[3] = {lhs, divisor, mv};
            const JitValueId nv = jit_builder_emit_value(&builder, op, type, operands, 3, imm, aux);
            jit_region_inst(region, jit_region_value_const(region, nv)->def)->resume_state = state;
            /* Both were appended to the block: put them where the division was. */
            const int n = block->insts.length;
            const JitInstId cid = c11__getitem(JitInstId, &block->insts, n - 2);
            const JitInstId nid = c11__getitem(JitInstId, &block->insts, n - 1);
            c11_vector__pop(&block->insts);
            c11_vector__pop(&block->insts);
            jit_scratch_insert(JitInstId, region->use_scratch ? &region->scratch : NULL, &block->insts, i, nid);
            jit_scratch_insert(JitInstId, region->use_scratch ? &region->scratch : NULL, &block->insts, i, cid);
            jit_scratch_push(JitInstId, region->use_scratch ? &region->scratch : NULL, &block->insts, term);
            jit_region_replace_all_uses(region, old, nv);
            jit_region_inst(region, id)->removed = true;
            i += 2;
            changed = true;
        }
    }
    return changed;
#else
    (void)region;
    return false;
#endif
}

/* Preserve immediate operands (especially constant divisors) through MIR lowering.
 * Floating constants retain real FPR definitions; no integer-to-double rounding
 * or NaN/signed-zero canonicalization is performed here. */
static void island_immediates(JitLirFunction* lir) {
    c11__foreach(JitLirBlock, &lir->blocks, def_block) {
        c11__foreach(JitLirInst, &def_block->insts, constant) {
            if(constant->removed || constant->op != JIT_LIR_CONST_I64 || constant->defs.count != 1 ||
               constant->aux == 2u) /* kept in a register (region_divmod_magic) */
                continue;
            JitLirOperand def = jit_lir_inst_defs(lir, constant)[0];
            if(def.kind != JIT_LIR_OPERAND_VREG) continue;
            JitLirOperand imm = jit_lir_imm_i64(constant->imm.i64, def.type);
            /* Regions may use a constant in any block (including phi copies). */
            c11__foreach(JitLirBlock, &lir->blocks, block) {
                c11__foreach(JitLirInst, &block->insts, inst) {
                    if(inst->removed) continue;
                    for(uint32_t i = 0; i < inst->uses.count; i++) {
                        JitLirOperand* use = c11__at(JitLirOperand, &lir->operands, inst->uses.offset + i);
                        if(use->kind == JIT_LIR_OPERAND_VREG && use->as.vreg == def.as.vreg) *use = imm;
                    }
                }
            }
            /* Deferred constant writes in resume states become immediates too. */
            c11__foreach(JitLirOperand, &lir->state_operands, operand) {
                if(operand->kind == JIT_LIR_OPERAND_VREG && operand->as.vreg == def.as.vreg) *operand = imm;
            }
            constant->removed = true;
        }
    }
}

/*
 * Is temporary `reg` (>= temp_base) read at or after `pc` before being
 * overwritten? The register lowering keeps temporaries block-local, so the
 * scan stops at the next block start or control transfer. Instructions whose
 * register operands are not modelled here (call windows, builders, ...) count
 * as reads, which keeps the answer conservative.
 */
static bool temp_read_later(const RegCode* code, const bool* entry, int pc, unsigned reg) {
    for(int p = pc; p < code->code.length; p++) {
        if(p > pc && entry[p]) return false;
        const RegBytecode inst = c11__getitem(RegBytecode, &code->code, p);
        const RegOpcode op = RBC_OP(inst);
        const unsigned a = RBC_A(inst), b = RBC_B(inst), c = RBC_C(inst);
        bool reads = false, writes = false, ends = false;
        if(is_island_op(op) || op == RBC_TRUEDIV) {
            reads = b == reg || (!is_arith_i8(op) && !is_compare_i8(op) && c == reg);
            writes = a == reg;
        } else {
            switch(op) {
                case RBC_NOP: break;
                case RBC_MOVE: case RBC_NOT: case RBC_NEG: case RBC_INVERT:
                    reads = b == reg;
                    writes = a == reg;
                    break;
                case RBC_LOAD_I16: case RBC_LOAD_CONST: case RBC_LOAD_BOOL:
                case RBC_LOAD_NONE: case RBC_LOAD_NIL:
                case RBC_LOAD_GLOBAL: case RBC_LOAD_GLOBAL_IC: case RBC_LOAD_GLOBAL_CALL_IC:
                case RBC_LOAD_NONLOCAL: case RBC_LOAD_NONLOCAL_IC: case RBC_LOAD_NONLOCAL_CALL_IC:
                    writes = a == reg;
                    break;
                case RBC_LOAD_SUBSCR: case RBC_LOAD_SUBSCR_OP: case RBC_LOAD_SUBSCR_BRANCH:
                    reads = b == reg || c == reg;
                    writes = a == reg;
                    break;
                case RBC_LOAD_ATTR: case RBC_LOAD_ATTR_IC: case RBC_LOAD_ATTR_OP_IC:
                case RBC_LOAD_ATTR_BRANCH_IC: /* reads and replaces A */
                case RBC_STORE_GLOBAL: case RBC_CHECK_BOUND:
                    reads = a == reg;
                    break;
                case RBC_STORE_SUBSCR:
                    reads = a == reg || b == reg || c == reg;
                    break;
                case RBC_RETURN:
                case RBC_JUMP_IF_TRUE: case RBC_JUMP_IF_FALSE:
                case RBC_JUMP_IF_TRUE_OR_POP: case RBC_JUMP_IF_FALSE_OR_POP:
                case RBC_CMP_I8_BRANCH:
                    reads = a == reg;
                    ends = true;
                    break;
                case RBC_CMP_BRANCH:
                    reads = a == reg || b == reg;
                    ends = true;
                    break;
                case RBC_JUMP: case RBC_RETURN_NONE:
                    ends = true;
                    break;
                default: return true;
            }
        }
        if(reads) return true;
        if(writes || ends) return false;
    }
    return false;
}

/* Registers a scalar-replaced object may occupy keep immediate writes: their
 * alias bit is cleared at the write (emit_scalar_alias_clear). */
static bool reg_may_alias_virtual(const JitEaResult* ea, unsigned reg) {
    for(int i = 0; ea != NULL && i < ea->virtual_count; i++)
        if(ea->virtuals[i].reg_bit[reg] >= 0) return true;
    return false;
}

typedef struct IslandWrite {
    JitValueId value; /* JIT_INVALID_VALUE: the register's memory is current */
    uint8_t kind;     /* 0 int, 1 bool, 2 float */
} IslandWrite;

typedef struct IslandBuilder {
    FrontendArena* arena;
    JitBuilder* builder;
    JitRegion* region;
    const RegCode* code;
    const bool* entry;
    const JitEaResult* ea;
    IslandWrite pending[TINYJIT_MAX_REGS];
    c11_vector exit_regs;   /* uint32_t */
    c11_vector exit_offset; /* uint32_t, indexed by state id */
    c11_vector keep;        /* JitValueId: raising operations kept even when dead */
    uint32_t deferred;
} IslandBuilder;

static void island_flush(IslandBuilder* ib, unsigned reg) {
    IslandWrite* write = &ib->pending[reg];
    if(write->value == JIT_INVALID_VALUE) return;
    mir_store_register(ib->builder, write->value, reg, write->kind, 0);
    write->value = JIT_INVALID_VALUE;
}

/* A register's new value: deferred until something can observe the register. */
static void island_write(IslandBuilder* ib, JitValueId value, unsigned dst, unsigned kind) {
    if(reg_may_alias_virtual(ib->ea, dst)) {
        ib->pending[dst].value = JIT_INVALID_VALUE;
        mir_store_register(ib->builder, value, dst, kind, 0);
        return;
    }
    if(ib->pending[dst].value != JIT_INVALID_VALUE) ib->deferred++; /* superseded */
    ib->pending[dst].value = value;
    ib->pending[dst].kind = (uint8_t)kind;
}

/* May the interpreter, resuming at `pc`, observe register `reg`? Named
 * locals and canonical stack slots always; temporaries only when read again. */
static bool island_observable(const IslandBuilder* ib, int pc, unsigned reg) {
    return reg < ib->code->temp_base || temp_read_later(ib->code, ib->entry, pc, reg);
}

/* Resume state of a guard at `pc`: the deferred writes it must perform. */
static JitStateId island_exit_state(IslandBuilder* ib, int pc) {
    JitValueId values[TINYJIT_MAX_REGS];
    uint16_t regs[TINYJIT_MAX_REGS];
    uint32_t count = 0;
    for(unsigned reg = 0; reg < (unsigned)ib->code->nregs; reg++) {
        const IslandWrite* write = &ib->pending[reg];
        if(write->value == JIT_INVALID_VALUE || !island_observable(ib, pc, reg)) continue;
        values[count] = write->value;
        regs[count++] = (uint16_t)(reg | ((unsigned)write->kind << 8));
    }
    if(count == 0) return JIT_INVALID_STATE;
    const JitStateId state = jit_region_add_state(ib->region, pc, values, count, NULL, 0);
    while((JitStateId)ib->exit_offset.length < state) FrontendArena__push(uint32_t, ib->arena, &ib->exit_offset, 0u);
    FrontendArena__push(uint32_t, ib->arena, &ib->exit_offset, (uint32_t)ib->exit_regs.length);
    for(uint32_t i = 0; i < count; i++) FrontendArena__push(uint32_t, ib->arena, &ib->exit_regs, regs[i]);
    return state;
}

static void island_attach_state(IslandBuilder* ib, JitValueId value, JitStateId state) {
    if(state == JIT_INVALID_STATE) return;
    const JitInstId def = jit_region_value(ib->region, value)->def;
    jit_region_inst(ib->region, def)->resume_state = state;
}

typedef struct MirInlinePlan {
    FuncDecl* decl;
    RegCode* code;
    unsigned base;
} MirInlinePlan;

/* Restrict this path to straight-line, profiled integer bodies without
 * observable effects. A guard may then safely restart the original call. */
static bool mir_inline_plan(const RegCode* caller, int pc, MirInlinePlan* plan) {
    const RegBytecode call = c11__getitem(RegBytecode, &caller->code, pc);
    if((RBC_OP(call) != RBC_CALL && RBC_OP(call) != RBC_CALL_IC) || RBC_C(call) != 0) return false;
    const uint16_t index = site_cache_index(caller, pc);
    if(index == REG_IC_NONE || index >= (uint32_t)caller->inline_caches.length) return false;
    const RegInlineCache* cache = c11__at(RegInlineCache, &caller->inline_caches, index);
    if(cache->kind != REG_IC_KIND_CALL || cache->variant != REG_CALL_CACHE_PY_SIMPLE ||
       cache->argc != RBC_B(call) || cache->guard1 == 0) return false;
    FuncDecl* decl = (FuncDecl*)cache->guard1;
    if(decl->type != FuncType_SIMPLE || Memo__guards_calls(decl)) return false;
    const unsigned argc = RBC_B(call);
    bool bound;
    if(decl->args.length == (int)argc) bound = false;
    else if(decl->args.length == (int)argc + 1) bound = true;
    else return false;
    if(bound) return false;
    const unsigned base = RBC_A(call) + 2u;
    if(base + (unsigned)decl->args.length > (unsigned)caller->nregs) return false;
    RegCode* code = RegVM__ensure_code(decl);
    if(code == NULL || code->nregs > TINYJIT_MIR_INLINE_REGS ||
       code->code.length < 2 || code->code.length > TINYJIT_LIR_MAX_ISLAND ||
       decl->args.length > code->nregs) return false;
    bool defined[TINYJIT_MIR_INLINE_REGS] = {false};
    for(int i = 0; i < decl->args.length; i++) defined[i] = true;
    bool arithmetic = false;
    for(int p = 0; p < code->code.length; p++) {
        const RegBytecode word = c11__getitem(RegBytecode, &code->code, p);
        const RegOpcode op = RBC_OP(word);
        const unsigned a = RBC_A(word), b = RBC_B(word), c = RBC_C(word);
        if(op == RBC_NOP) continue;
        if(op == RBC_RETURN) {
            if(p != code->code.length - 1 || a >= code->nregs || !defined[a] || !arithmetic) return false;
            *plan = (MirInlinePlan){decl, code, base};
            return true;
        }
        if(a >= code->nregs) return false;
        if(op == RBC_LOAD_I16) {
            defined[a] = true;
            continue;
        }
        if(op == RBC_MOVE) {
            if(b >= code->nregs || !defined[b]) return false;
            defined[a] = true;
            continue;
        }
        const JitLirOpcode lir_op = int_binary_lir(op);
        if(lir_op != JIT_LIR_ADD_I64 && lir_op != JIT_LIR_SUB_I64 && lir_op != JIT_LIR_MUL_I64 &&
           lir_op != JIT_LIR_AND_I64 && lir_op != JIT_LIR_OR_I64 && lir_op != JIT_LIR_XOR_I64)
            return false;
        const bool immediate = is_arith_i8(op);
        if(b >= code->nregs || !defined[b] || (!immediate && (c >= code->nregs || !defined[c])))
            return false;
        const RegProfileSite* site = RegProfile__site(code, p);
        uint32_t pair = 0;
        const uint32_t ints = (uint32_t)(uint16_t)tp_int | ((uint32_t)(uint16_t)tp_int << 16);
        if(site == NULL || site->types.first_count == 0 ||
           RegProfile__type_pair_confidence_16(&site->types, &pair) < 0xC000u || pair != ints)
            return false;
        defined[a] = true;
        arithmetic = true;
    }
    return false;
}

static JitValueId mir_inline_body(IslandBuilder* ib, const MirInlinePlan* plan) {
    JitValueId regs[TINYJIT_MIR_INLINE_REGS];
    for(unsigned i = 0; i < TINYJIT_MIR_INLINE_REGS; i++) regs[i] = JIT_INVALID_VALUE;
    JitTypeInfo integer = jit_type_exact(JIT_TYPE_I64, JIT_KNOWN_INT);
    JitImmediate expected = {.u32 = tp_int};
    for(int i = 0; i < plan->decl->args.length; i++)
        regs[i] = jit_builder_emit_value(ib->builder, JIT_OP_GUARDED_REG, integer,
                                         NULL, 0, expected, plan->base + (unsigned)i);
    for(int pc = 0; pc < plan->code->code.length; pc++) {
        const RegBytecode word = c11__getitem(RegBytecode, &plan->code->code, pc);
        const RegOpcode op = RBC_OP(word);
        const unsigned a = RBC_A(word), b = RBC_B(word), c = RBC_C(word);
        if(op == RBC_NOP) continue;
        if(op == RBC_RETURN) return regs[a];
        if(op == RBC_MOVE) regs[a] = regs[b];
        else if(op == RBC_LOAD_I16) regs[a] = jit_builder_const_i64(ib->builder, RBC_SBX(word));
        else {
            JitValueId args[2] = {regs[b], is_arith_i8(op) ? jit_builder_const_i64(ib->builder, (int8_t)c)
                                                           : regs[c]};
            JitImmediate zero = {0};
            regs[a] = jit_builder_emit_value(ib->builder, numeric_mir_opcode(op, false),
                                             integer, args, 2, zero, 0);
        }
    }
    return JIT_INVALID_VALUE;
}

static bool allocate_island_lir(TinyJitIsland* island, int first);

static bool build_truth_island(TinyJitIsland* island, const RegCode* code, int first) {
    const RegBytecode load = c11__getitem(RegBytecode, &code->code, first);
    const RegBytecode branch = c11__getitem(RegBytecode, &code->code, first + 1);
    const RegOpcode op = RBC_OP(branch);
    island->first_pc = first;
    island->last_pc = first + 2;
    JitRegion region;
    jit_region_init(&region, JIT_REGION_FUNCTION, code, first, -1);
    jit_region_enable_scratch(&region);
    const JitBlockId entry = jit_region_add_block(&region, 1u, JIT_BLOCK_ENTRY);
    const JitBlockId taken = jit_region_add_block(&region, 1u, 0);
    const JitBlockId fallthrough = jit_region_add_block(&region, 1u, 0);
    region.entry_block = entry;
    JitBuilder builder;
    jit_builder_init(&builder, &region, entry);
    jit_builder_set_source(&builder, first, -1);
    JitImmediate effect_marker = {.u64 = TINYJIT_EFFECT_SITE};
    JitInstId effect = jit_builder_emit(&builder, effect_site_opcode(RBC_OP(load)),
                                        jit_type_unknown(JIT_TYPE_VOID), NULL, 0, effect_marker,
                                        (uint32_t)RBC_OP(load));
    jit_region_inst(&region, effect)->effects |= JIT_EFFECT_WRITE_RUNTIME | JIT_EFFECT_CALL |
                                                  JIT_EFFECT_RAISE | JIT_EFFECT_BARRIER;
    jit_builder_set_source(&builder, first + 1, -1);
    JitImmediate truth_marker = {.u64 = TINYJIT_TRUTH_SITE};
    const JitValueId truth = jit_builder_emit_value(&builder, JIT_OP_CALL_HELPER,
        jit_type_exact(JIT_TYPE_BOOL, JIT_KNOWN_BOOL), NULL, 0, truth_marker, RBC_A(branch));
    jit_builder_branch(&builder, truth, op == RBC_JUMP_IF_TRUE ? taken : fallthrough,
                       op == RBC_JUMP_IF_TRUE ? fallthrough : taken);
    JitImmediate zero = {0};
    jit_builder_set_block(&builder, taken);
    jit_builder_emit(&builder, JIT_OP_RETURN, jit_type_unknown(JIT_TYPE_VOID), NULL, 0, zero,
                     (uint32_t)(first + 1 + RBC_SBX(branch)) + 1u);
    jit_builder_set_block(&builder, fallthrough);
    jit_builder_emit(&builder, JIT_OP_RETURN, jit_type_unknown(JIT_TYPE_VOID), NULL, 0, zero,
                     (uint32_t)(first + 2) + 1u);
    char reason[256];
    jit_region_rebuild_cfg(&region);
    bool ok = optimize_mir(&region, reason, sizeof(reason));
    if(!ok) {
        jit_trace(NULL, "MIR truth pc=%d optimization failed: %s", first, reason);
    } else {
        JitBackendError error;
        ok = lower_mir(&region, &island->lir, &error);
        if(!ok) jit_trace(NULL, "MIR truth pc=%d lowering failed: %s", first, error.message);
    }
    jit_region_destroy(&region);
    if(!ok) return false;
    jit_trace(NULL, "MIR pc=%d..%d fused load/truth/branch", first, first + 2);
    if(!allocate_island_lir(island, first)) return false;
    if(jit_trace_enabled() && getenv("TINYPY_JIT_TRACE_LIR") != NULL) {
        jit_lir_dump(&island->lir, NULL, NULL);
        fflush(stdout);
    }
    return true;
}

/* Operations whose guard can fail after their inputs were checked. */
static bool mir_op_can_exit(JitOpcode op) {
    switch(op) {
        case JIT_OP_ADD_I64: case JIT_OP_SUB_I64: case JIT_OP_MUL_I64:
        case JIT_OP_DIV_I64: case JIT_OP_MOD_I64: case JIT_OP_SHL_I64: case JIT_OP_SHR_I64:
        case JIT_OP_DIV_F64: case JIT_OP_FLOORDIV_F64: case JIT_OP_MOD_F64:
        case JIT_OP_POW_F64: /* its fast form guards the base range (emit_region_pow_fast) */
        case JIT_OP_NEG_I64:
            return true;
        default: return false;
    }
}

/*
 * POW_F64 with a constant exponent dmath_pow computes by multiplications and
 * a square root (dmath_pow_fast_exponent): the instruction gets the exponent
 * as its immediate and no longer calls, it guards the base range
 * (DMATH_POW_FAST_MIN..MAX, else a side exit) and emits the same operations
 * in the same order (emit_region_pow_fast), so native and interpreted
 * results stay bit-identical. Returns the code the emitter switches on.
 */
static uint32_t pow_fast_code(double y) {
    return y == -1.5 ? 1u : y == 1.5 ? 2u : y == -0.5 ? 3u : y == 0.5 ? 4u : y == 2.0 ? 5u : y == -2.0 ? 6u
         : y == 3.0 ? 7u : y == -1.0 ? 8u : 0u;
}

static void mark_pow_fast(JitRegion* region, JitValueId result, JitValueId exponent) {
    const JitInst* def = jit_region_inst_const(region, jit_region_value_const(region, exponent)->def);
    if(def->op != JIT_OP_CONST_F64) return;
    const uint32_t code = pow_fast_code(def->imm.f64);
    if(code == 0 || !dmath_pow_fast_exponent(def->imm.f64)) return;
    JitInst* inst = jit_region_inst(region, jit_region_value_const(region, result)->def);
    inst->imm.u32 = code;
    inst->effects = JIT_EFFECT_READ_RUNTIME; /* a guard exit, no call */
}

/* ...and those whose failure raises in the interpreter even when the result
 * is dead (overflow merely wraps there): DCE must not remove them. */
static bool mir_op_can_raise(JitOpcode op) {
    return mir_op_can_exit(op) && op != JIT_OP_ADD_I64 && op != JIT_OP_SUB_I64 && op != JIT_OP_MUL_I64 &&
           op != JIT_OP_NEG_I64;
}

/*
 * Build, optimize and register-allocate one island. Results stay in SSA
 * values and their register writes are deferred: a write is emitted at the
 * island end only when the interpreter could still observe that register,
 * and a write superseded within the island is dropped. Every guard carries a
 * resume state with the deferred writes visible at its PC, which its exit
 * stub performs before the interpreter resumes, so the state the interpreter
 * sees is still exactly the unoptimized one.
 */
static bool build_lir_island(TinyJitIsland* island, const RegCode* code, const CodeObject* source, const bool* entry,
                             const uint8_t* kind, const JitEaResult* ea,
                             int first, int last, bool floating) {
    island->first_pc = first;
    island->last_pc = last;
    JitRegion region;
    jit_region_init(&region, JIT_REGION_FUNCTION, code, first, -1);
    jit_region_enable_scratch(&region);
    JitBlockId block = jit_region_add_block(&region, 1u, JIT_BLOCK_ENTRY);
    region.entry_block = block;
    JitBuilder builder;
    jit_builder_init(&builder, &region, block);
    IslandBuilder* ib = FrontendArena__alloc(&region.scratch, sizeof(*ib));
    if(ib == NULL) {
        jit_region_destroy(&region);
        return false;
    }
    ib->builder = &builder;
    ib->arena = island->arena;
    ib->region = &region;
    ib->code = code;
    ib->entry = entry;
    ib->ea = ea;
    for(unsigned i = 0; i < TINYJIT_MAX_REGS; i++) ib->pending[i].value = JIT_INVALID_VALUE;
    c11_vector__ctor(&ib->exit_regs, sizeof(uint32_t));
    c11_vector__ctor(&ib->exit_offset, sizeof(uint32_t));
    c11_vector__ctor(&ib->keep, sizeof(JitValueId));
    ib->deferred = 0;
    JitTypeInfo type = floating ? jit_type_exact(JIT_TYPE_F64, JIT_KNOWN_FLOAT)
                               : jit_type_exact(JIT_TYPE_I64, JIT_KNOWN_INT);
    JitValueId cache[TINYJIT_MAX_REGS];
    py_Type cache_types[TINYJIT_MAX_REGS] = {0};
    for(unsigned i = 0; i < TINYJIT_MAX_REGS; i++) cache[i] = JIT_INVALID_VALUE;
    bool built = false;
    for(int pc = first; pc < last; pc++) {
        RegBytecode word = c11__getitem(RegBytecode, &code->code, pc);
        RegOpcode op = RBC_OP(word);
        unsigned dst = RBC_A(word), lhs = RBC_B(word), rhs = RBC_C(word);
        jit_builder_set_source(&builder, pc, -1);
        if(op == RBC_NOP) continue;
        const bool subscript_binary_helper = pc > first &&
            RBC_OP(c11__getitem(RegBytecode, &code->code, first)) == RBC_LOAD_SUBSCR_OP &&
            kind[pc] == TINYJIT_SITE_HELPER && is_subscript_arithmetic(op) &&
            RegVM__jit_step_fn(op) != NULL;
        if(island_effect_site(code, kind, ea, pc) || subscript_binary_helper) {
            for(unsigned reg = 0; reg < (unsigned)code->nregs; reg++) {
                island_flush(ib, reg);
                cache[reg] = JIT_INVALID_VALUE;
                cache_types[reg] = 0;
            }
            if(ib->keep.length != 0) {
                JitImmediate zero = {0};
                JitInstId keep = jit_builder_emit(&builder, JIT_OP_SAFEPOINT, jit_type_unknown(JIT_TYPE_VOID),
                    (const JitValueId*)ib->keep.data, (uint32_t)ib->keep.length, zero, 0);
                jit_region_inst(&region, keep)->effects = JIT_EFFECT_NONE;
                c11_vector__clear(&ib->keep);
            }
            MirInlinePlan plan;
            if(mir_inline_plan(code, pc, &plan)) {
                if(island->inline_decls == NULL) {
                    island->inline_decls = FrontendArena__calloc(island->arena, (size_t)(last - first),
                                                                 sizeof(*island->inline_decls));
                    if(island->inline_decls == NULL) goto mir_done;
                }
                island->inline_decls[pc - first] = plan.decl;
                JitImmediate marker = {.u64 = TINYJIT_INLINE_SITE};
                jit_builder_emit(&builder, JIT_OP_CALL_HELPER, jit_type_unknown(JIT_TYPE_VOID),
                                 NULL, 0, marker, (uint32_t)op);
                const JitValueId result = mir_inline_body(ib, &plan);
                if(result == JIT_INVALID_VALUE) goto mir_done;
                island_write(ib, result, dst, 0u);
                cache[dst] = result;
                cache_types[dst] = tp_int;
                jit_trace(NULL, "MIR pc=%d inlined integer body", pc);
                continue;
            }
            JitImmediate marker = {.u64 = TINYJIT_EFFECT_SITE};
            JitOpcode effect_op = subscript_binary_helper ? JIT_OP_CALL_HELPER : effect_site_opcode(op);
            JitInstId effect = jit_builder_emit(&builder, effect_op, jit_type_unknown(JIT_TYPE_VOID),
                                                NULL, 0, marker, (uint32_t)op);
            jit_region_inst(&region, effect)->effects |= JIT_EFFECT_WRITE_RUNTIME | JIT_EFFECT_CALL |
                                                         JIT_EFFECT_RAISE | JIT_EFFECT_BARRIER;
            if(jit_trace_enabled()) jit_trace(NULL, "MIR pc=%d effect=%s", pc, RegOpcode__name(op));
            continue;
        }
        if(op == RBC_LOAD_I16 || op == RBC_LOAD_CONST) {
            py_Type constant_type = tp_int;
            int64_t integer = RBC_SBX(word);
            double real = 0;
            if(op == RBC_LOAD_CONST) {
                if(RBC_BX(word) >= source->consts.length) goto mir_done;
                const py_TValue* constant = c11__at(py_TValue, &source->consts, RBC_BX(word));
                constant_type = constant->type;
                if(constant_type == tp_int) integer = constant->_i64;
                else if(constant_type == tp_float) real = constant->_f64;
                else goto mir_done;
            }
            JitValueId value = constant_type == tp_int ? jit_builder_const_i64(&builder, integer)
                                                       : jit_builder_const_f64(&builder, real);
            island_write(ib, value, dst, constant_type == tp_int ? 0u : 2u);
            if((constant_type == tp_float) == floating) {
                cache[dst] = value;
                cache_types[dst] = constant_type;
            } else {
                cache[dst] = JIT_INVALID_VALUE;
                cache_types[dst] = 0;
            }
            continue;
        }
        if(op == RBC_LOAD_NIL) {
            if(dst >= code->nregs || ea->virtual_count != 0) goto mir_done;
            ib->pending[dst].value = JIT_INVALID_VALUE;
            cache[dst] = JIT_INVALID_VALUE;
            cache_types[dst] = 0;
            JitValueId dummy = jit_builder_const_i64(&builder, 0);
            mir_store_register(&builder, dummy, dst, 7u, 0);
            continue;
        }
        if(op == RBC_MOVE) {
            if(dst >= code->nregs || lhs >= code->nregs) goto mir_done;
            if(cache[lhs] == JIT_INVALID_VALUE) {
                if(ea->virtual_count != 0) goto mir_done;
                island_flush(ib, lhs);
                ib->pending[dst].value = JIT_INVALID_VALUE;
                JitValueId dummy = jit_builder_const_i64(&builder, 0);
                mir_store_register(&builder, dummy, dst, 3u, lhs);
                cache[dst] = JIT_INVALID_VALUE;
                cache_types[dst] = 0;
                continue;
            }
            unsigned kind = floating ? (cache_types[lhs] == tp_float ? 2u : 3u) : 0u;
            if(kind == 3u) {
                /* An int read by a float island: copy the boxed value itself. */
                island_flush(ib, lhs);
                ib->pending[dst].value = JIT_INVALID_VALUE;
                mir_store_register(&builder, cache[lhs], dst, kind, lhs);
            } else {
                island_write(ib, cache[lhs], dst, kind);
            }
            cache[dst] = cache[lhs];
            cache_types[dst] = cache_types[lhs];
            continue;
        }
        const bool unary = op == RBC_NEG || op == RBC_INVERT || op == RBC_NOT;
        py_Type input_types[2] = {floating && (unary || is_identity_op(op)) ? tp_float : tp_int,
                                 floating && is_identity_op(op) ? tp_float : tp_int};
        if(floating && !unary && !is_identity_op(op) &&
           !profile_float_inputs(code, pc, op, input_types)) goto mir_done;
        if(op == RBC_NEG) {
            const JitStateId state = island_exit_state(ib, pc);
            JitImmediate expected = {.u32 = TINYJIT_VERSION_CHECK};
            JitValueId guard = jit_builder_emit_value(&builder, JIT_OP_GUARDED_REG,
                jit_type_exact(JIT_TYPE_I64, JIT_KNOWN_INT), NULL, 0, expected, 0);
            island_attach_state(ib, guard, state);
        }
        int64_t divisor = 0;
        bool const_divisor = !unary && island_const_divisor(code, entry, first, pc, op, rhs, &divisor);
        bool immediate = !unary && (is_arith_i8(op) || is_compare_i8(op) || const_divisor);
        if(dst >= code->nregs || lhs >= code->nregs || (!unary && !immediate && rhs >= code->nregs))
            goto mir_done;
        unsigned regs[2] = {lhs, rhs};
        JitValueId inputs[2];
        for(int i = 0; i < (unary || immediate ? 1 : 2); i++) {
            unsigned reg = regs[i];
            if(cache[reg] == JIT_INVALID_VALUE || cache_types[reg] != input_types[i]) {
                /* The guard reads the register's memory: make it current first. */
                island_flush(ib, reg);
                const JitStateId state = island_exit_state(ib, pc);
                JitImmediate expected = {.u32 = (uint32_t)input_types[i]};
                cache[reg] = jit_builder_emit_value(&builder, JIT_OP_GUARDED_REG, type,
                                                     NULL, 0, expected, reg);
                cache_types[reg] = input_types[i];
                island_attach_state(ib, cache[reg], state);
            }
            inputs[i] = cache[reg];
        }
        if(immediate) {
            int64_t value = const_divisor ? divisor : (int8_t)rhs;
            inputs[1] = floating ? jit_builder_const_f64(&builder, (double)value)
                                 : jit_builder_const_i64(&builder, value);
        }
        if(op == RBC_NOT)
            inputs[1] = floating ? jit_builder_const_f64(&builder, 0.0) : jit_builder_const_i64(&builder, 0);
        JitOpcode mir_op = numeric_mir_opcode(op, floating);
        if(mir_op == JIT_OP_NOP) goto mir_done;
        const JitStateId state = mir_op_can_exit(mir_op) ? island_exit_state(ib, pc) : JIT_INVALID_STATE;
        const bool boolean = is_boolean_result(op);
        JitTypeInfo result_type = boolean ? jit_type_exact(JIT_TYPE_BOOL, JIT_KNOWN_BOOL) : type;
        JitImmediate zero = {0};
        JitValueId result = jit_builder_emit_value(&builder, mir_op, result_type, inputs,
                                                  unary && op != RBC_NOT ? 1 : 2, zero, 0);
        island_attach_state(ib, result, state);
        if(mir_op == JIT_OP_POW_F64) mark_pow_fast(&region, result, inputs[1]);
        if(mir_op_can_raise(mir_op)) FrontendArena__push(JitValueId, &region.scratch, &ib->keep, result);
        island_write(ib, result, dst, boolean ? 1u : floating ? 2u : 0u);
        cache[dst] = boolean ? JIT_INVALID_VALUE : result;
        cache_types[dst] = floating ? tp_float : tp_int;
    }
    {
        /* Leaving the island: perform the writes the following code can observe. */
        for(unsigned reg = 0; reg < (unsigned)code->nregs; reg++) {
            if(ib->pending[reg].value == JIT_INVALID_VALUE) continue;
            if(island_observable(ib, last, reg)) island_flush(ib, reg);
            else ib->deferred++;
        }
        JitImmediate zero = {0};
        jit_builder_emit(&builder, JIT_OP_RETURN, jit_type_unknown(JIT_TYPE_VOID),
                         (const JitValueId*)ib->keep.data, (uint32_t)ib->keep.length, zero, 0);
        char reason[256];
        built = optimize_mir(&region, reason, sizeof(reason));
        if(built) exit_offsets_extend(&region, ib->arena, &ib->exit_offset);
        if(!built) {
            jit_trace(NULL, "MIR pc=%d optimization failed: %s", first, reason);
            goto mir_done;
        }
        if(jit_trace_enabled()) {
            unsigned remaining = 0;
            c11__foreach(JitInst, &region.insts, inst) if(!inst->removed) remaining++;
            jit_trace(NULL, "MIR pc=%d..%d: %d -> %u instructions, %u deferred writes", first, last,
                      region.insts.length, remaining, ib->deferred);
        }
        JitBackendError error;
        built = lower_mir(&region, &island->lir, &error);
        if(!built) jit_trace(NULL, "MIR pc=%d lowering failed: %s", first, error.message);
    }
mir_done:
    island->deferred_writes = ib->deferred;
    if(built) {
        /* Ownership of the exit descriptors moves to the island. */
        island->exit_regs = (uint32_t*)ib->exit_regs.data;
        island->exit_offset = (uint32_t*)ib->exit_offset.data;
        c11_vector__ctor(&ib->exit_regs, sizeof(uint32_t));
        c11_vector__ctor(&ib->exit_offset, sizeof(uint32_t));
    }
    jit_region_destroy(&region);
    if(!built) return false;
    return allocate_island_lir(island, first);
}

/* A compare whose only use is the branch right after it: the emitter jumps on
 * the condition instead of materializing a 0/1 value first. */
/* Most LIR blocks a region may have (labels, layout). */
#define TINYJIT_REGION_LIR_BLOCKS 512
#define TINYJIT_LIR_FUSED_COMPARE (1u << 30)
/* Folded into the next instruction (see lir_fold_pair): an AND or a
 * power-of-two MOD whose only use is a fused compare with zero (a bit or
 * mask test, MASK_TEST on the compare), or a constant right shift whose only
 * use is an AND with a low mask (a bit field, EXTRACT on the AND). */
#define TINYJIT_LIR_FOLDED (1u << 29)
#define TINYJIT_LIR_MASK_TEST (1u << 28)
#define TINYJIT_LIR_EXTRACT (1u << 27)

static bool mark_fused_compares(JitLirFunction* lir) {
    const int vreg_count = lir->vregs.length;
    if(vreg_count <= 0) return true;
    uint16_t* uses = lir->use_scratch
        ? FrontendArena__calloc(&lir->scratch, (size_t)vreg_count, sizeof(uint16_t))
        : calloc((size_t)vreg_count, sizeof(uint16_t));
    if(uses == NULL) return false;
#define TINY_COUNT_USE(operand)                                                                    \
    do {                                                                                           \
        const JitLirOperand _o = (operand);                                                        \
        if(_o.kind == JIT_LIR_OPERAND_VREG && (int)_o.as.vreg < vreg_count && uses[_o.as.vreg] < 2) \
            uses[_o.as.vreg]++;                                                                    \
    } while(0)
    c11__foreach(JitLirBlock, &lir->blocks, block) {
        c11__foreach(JitLirInst, &block->insts, inst) {
            if(inst->removed) continue;
            const JitLirOperand* operands = jit_lir_inst_uses(lir, inst);
            for(uint32_t i = 0; i < inst->uses.count; i++) TINY_COUNT_USE(operands[i]);
        }
    }
    c11__foreach(JitLirOperand, &lir->state_operands, operand) TINY_COUNT_USE(*operand);
    c11__foreach(JitLirEdgeCopy, &lir->edge_copies, copy) {
        c11__foreach(JitLirOperand, &copy->srcs, operand) TINY_COUNT_USE(*operand);
    }
#undef TINY_COUNT_USE
    c11__foreach(JitLirBlock, &lir->blocks, block) {
        JitLirInst* previous = NULL;
        c11__foreach(JitLirInst, &block->insts, inst) {
            if(inst->removed || inst->op == JIT_LIR_NOP) continue;
            if(inst->op == JIT_LIR_BRANCH && previous != NULL && inst->uses.count == 1 &&
               (previous->op == JIT_LIR_CMP_I64 || previous->op == JIT_LIR_CMP_F64) &&
               previous->defs.count == 1 && previous->state == JIT_INVALID_LIR_STATE) {
                const JitLirOperand def = jit_lir_inst_defs(lir, previous)[0];
                const JitLirOperand use = jit_lir_inst_uses(lir, inst)[0];
                if(def.kind == JIT_LIR_OPERAND_VREG && use.kind == JIT_LIR_OPERAND_VREG &&
                   def.as.vreg == use.as.vreg && (int)def.as.vreg < vreg_count && uses[def.as.vreg] == 1)
                    previous->flags |= TINYJIT_LIR_FUSED_COMPARE;
            }
            previous = inst;
        }
    }
    /* Checked adds and subtracts whose exits can recompute their first operand. */
    c11__foreach(JitLirBlock, &lir->blocks, block) {
        c11__foreach(JitLirInst, &block->insts, inst) {
            if(inst->removed || (inst->op != JIT_LIR_ADD_I64 && inst->op != JIT_LIR_SUB_I64) ||
               inst->state == JIT_INVALID_LIR_STATE || inst->imm.u32 == TINYJIT_INT_WRAPS || inst->defs.count != 1 ||
               inst->uses.count != 2)
                continue;
            const JitLirOperand* operands = jit_lir_inst_uses(lir, inst);
            if(operands[0].kind == JIT_LIR_OPERAND_VREG &&
               (operands[1].kind == JIT_LIR_OPERAND_IMM_I64 ||
                (operands[1].kind == JIT_LIR_OPERAND_VREG && operands[1].as.vreg != operands[0].as.vreg)))
                inst->flags |= JIT_LIR_FLAG_RESTORABLE;
        }
    }
    /* Masks tested against zero first: an AND they fold cannot also be a bit field. */
    for(int pass = 0; pass < 2; pass++) {
        c11__foreach(JitLirBlock, &lir->blocks, block) {
            JitLirInst* previous = NULL;
            c11__foreach(JitLirInst, &block->insts, inst) {
                if(inst->removed || inst->op == JIT_LIR_NOP || inst->op == JIT_LIR_SAFEPOINT) continue;
                JitLirInst* producer = previous;
                previous = inst;
                if(producer == NULL || producer->defs.count != 1 || producer->uses.count != 2 || inst->uses.count != 2 ||
                   (producer->flags & TINYJIT_LIR_FOLDED) != 0u || (inst->flags & TINYJIT_LIR_FOLDED) != 0u)
                    continue;
                const JitLirOperand def = jit_lir_inst_defs(lir, producer)[0];
                const JitLirOperand* operands = jit_lir_inst_uses(lir, inst);
                const JitLirOperand by = jit_lir_inst_uses(lir, producer)[1];
                if(def.kind != JIT_LIR_OPERAND_VREG || (int)def.as.vreg >= vreg_count || uses[def.as.vreg] != 1 ||
                   operands[0].kind != JIT_LIR_OPERAND_VREG || operands[0].as.vreg != def.as.vreg ||
                   operands[1].kind != JIT_LIR_OPERAND_IMM_I64 || by.kind != JIT_LIR_OPERAND_IMM_I64)
                    continue;
                const int64_t k = by.as.i64, m = operands[1].as.i64;
                if(pass == 0) {
                    if(inst->op == JIT_LIR_CMP_I64 && (inst->flags & TINYJIT_LIR_FUSED_COMPARE) != 0u && m == 0 &&
                       (inst->aux == JIT_LIR_COND_EQ || inst->aux == JIT_LIR_COND_NE) &&
                       (producer->op == JIT_LIR_AND_I64 ||
                        (producer->op == JIT_LIR_MOD_I64 && k >= 2 && (k & (k - 1)) == 0))) {
                        producer->flags |= TINYJIT_LIR_FOLDED;
                        inst->flags |= TINYJIT_LIR_MASK_TEST;
                    }
                } else if(inst->op == JIT_LIR_AND_I64 && producer->op == JIT_LIR_SHR_I64 && k >= 0 && k < 64 && m > 0 &&
                          ((uint64_t)m & ((uint64_t)m + 1u)) == 0u && 64 - __builtin_clzll((uint64_t)m) + k <= 64) {
                    producer->flags |= TINYJIT_LIR_FOLDED;
                    inst->flags |= TINYJIT_LIR_EXTRACT;
                }
            }
        }
    }
    if(!lir->use_scratch) free(uses);
    return true;
}

static bool allocate_island_lir_untimed(TinyJitIsland* island, int first);

static bool allocate_island_lir(TinyJitIsland* island, int first) {
    const int64_t t0 = time_monotonic_ns();
    const bool ok = allocate_island_lir_untimed(island, first);
    tinyjit_phase_ns[PHASE_REGALLOC] += time_monotonic_ns() - t0;
    return ok;
}

/* Constant operands, verification and graph-coloring register allocation of
 * an island's or region's LIR. */
/* The last instruction of a LIR block that emits anything, or NULL. */
static const JitLirInst* lir_block_last(const JitLirBlock* block) {
    for(int i = block->insts.length - 1; i >= 0; i--) {
        const JitLirInst* inst = c11__at(JitLirInst, &block->insts, i);
        if(!inst->removed && inst->op != JIT_LIR_NOP) return inst;
    }
    return NULL;
}

/*
 * A region's blocks in emission order, after register allocation: each is
 * followed by the successor it prefers (a JUMP's target, a branch's first
 * successor in bytecode order), so the hot path falls through instead of
 * jumping, and region exits (blocks ending in RETURN) go last. Block 0 stays
 * the entry; a block without a terminator stays right before the block it
 * falls into, and an island's end (RETURN 0) stays last (else the order is
 * kept). Renumbers the blocks and everything naming them.
 */
static bool lir_layout_region(TinyJitIsland* island) {
    JitLirFunction* lir = &island->lir;
    const int n = lir->blocks.length;
    if(n <= 2 || n > TINYJIT_REGION_LIR_BLOCKS) return true;
    uint16_t order[TINYJIT_REGION_LIR_BLOCKS], position[TINYJIT_REGION_LIR_BLOCKS];
    bool placed[TINYJIT_REGION_LIR_BLOCKS], exiting[TINYJIT_REGION_LIR_BLOCKS];
    int8_t kind[TINYJIT_REGION_LIR_BLOCKS]; /* 0 JUMP/BRANCH, 1 region exit, 2 falls through, 3 island end */
    for(int b = 0; b < n; b++) {
        const JitLirInst* last = lir_block_last(c11__at(JitLirBlock, &lir->blocks, b));
        placed[b] = false;
        if(last != NULL && (last->op == JIT_LIR_JUMP || last->op == JIT_LIR_BRANCH)) kind[b] = 0;
        else if(last != NULL && last->op == JIT_LIR_RETURN) kind[b] = last->aux != 0 ? 1 : 3;
        else kind[b] = 2;
        if(kind[b] == 3 && b != n - 1) return true;
        exiting[b] = b != 0 && kind[b] != 0 && kind[b] != 2;
    }
    int count = 0;
    while(count < n) {
        int cur = -1;
        for(int pass = 0; pass < 2 && cur < 0; pass++)
            for(int b = 0; b < n && cur < 0; b++)
                if(!placed[b] && kind[b] != 3 && (pass == 1 || !exiting[b])) cur = b;
        if(cur < 0) cur = n - 1; /* the island's end */
        while(cur >= 0 && !placed[cur]) {
            placed[cur] = true;
            order[count++] = (uint16_t)cur;
            const JitLirInst* last = lir_block_last(c11__at(JitLirBlock, &lir->blocks, cur));
            int next = -1;
            if(kind[cur] == 2) {
                next = cur + 1; /* must follow */
            } else if(kind[cur] == 0 && last->op == JIT_LIR_JUMP) {
                next = (int)last->target;
            } else if(kind[cur] == 0) {
                const int t = (int)last->target, f = (int)last->target2;
                const bool t_ok = t >= 0 && t < n && !placed[t] && !exiting[t];
                const bool f_ok = f >= 0 && f < n && !placed[f] && !exiting[f];
                next = t_ok && (!f_ok || t < f) ? t : f_ok ? f : -1;
            }
            if(next < 0 || next >= n || placed[next] || kind[next] == 3 || (exiting[next] && kind[cur] != 2)) next = -1;
            cur = next;
        }
    }
    bool same = true;
    for(int i = 0; i < n; i++) {
        position[order[i]] = (uint16_t)i;
        if(order[i] != i) same = false;
    }
    if(same) return true;
    /* Fall-through blocks must still precede their successor. */
    for(int b = 0; b < n; b++)
        if(kind[b] == 2 && (b + 1 >= n || position[b + 1] != position[b] + 1)) return true;
    JitLirBlock* moved = lir->use_scratch ? FrontendArena__calloc(&lir->scratch, (size_t)n, sizeof(JitLirBlock))
                                          : calloc((size_t)n, sizeof(JitLirBlock));
    if(moved == NULL) return false;
    for(int i = 0; i < n; i++) {
        moved[i] = *c11__at(JitLirBlock, &lir->blocks, order[i]);
        moved[i].id = (JitLirBlockId)i;
    }
    for(int i = 0; i < n; i++) *c11__at(JitLirBlock, &lir->blocks, i) = moved[i];
    if(!lir->use_scratch) free(moved);
    c11__foreach(JitLirBlock, &lir->blocks, block) {
        c11__foreach(JitLirInst, &block->insts, inst) {
            if(inst->op != JIT_LIR_JUMP && inst->op != JIT_LIR_BRANCH) continue;
            if(inst->target < (JitLirBlockId)n) inst->target = position[inst->target];
            if(inst->op == JIT_LIR_BRANCH && inst->target2 < (JitLirBlockId)n) inst->target2 = position[inst->target2];
        }
    }
    c11__foreach(JitLirOperand, &lir->operands, operand) {
        if(operand->kind == JIT_LIR_OPERAND_BLOCK && operand->as.block < (JitLirBlockId)n)
            operand->as.block = position[operand->as.block];
    }
    c11__foreach(JitLirEdgeCopy, &lir->edge_copies, copy) {
        if(copy->from < (JitLirBlockId)n) copy->from = position[copy->from];
        if(copy->to < (JitLirBlockId)n) copy->to = position[copy->to];
    }
    for(uint32_t k = 0; k < island->entry_count; k++)
        if(island->entry_blocks[k] < (uint32_t)n) island->entry_blocks[k] = position[island->entry_blocks[k]];
    jit_lir_rebuild_cfg(lir);
    return true;
}

static bool allocate_island_lir_untimed(TinyJitIsland* island, int first) {
    JitLirFunction* lir = &island->lir;
    island_immediates(lir);
    if(!mark_fused_compares(lir)) {
        jit_trace(NULL, "island pc=%d: out of memory marking fused compares", first);
        return false;
    }
    char error[256];
    if(!jit_lir_verify(lir, error, sizeof(error))) {
        jit_trace(NULL, "island pc=%d verification failed: %s", first, error);
        return false;
    }
    JitGraphColorConfig config;
    jit_graph_color_config_init(&config);
    config.gpr_scratch_count = TINYJIT_LIR_GPRS;
    config.reserved_gpr_scratch = TINYJIT_LIR_RESERVED_GPRS; /* R0/R1: emitter temporaries */
    config.gpr_saved_count = 3 + TINYJIT_LIR_EXTRA_SAVED;
    config.reserved_gpr_saved = 3; /* S0-S2 hold registers, run state, entry PC. */
    config.fpr_scratch_count = TINYJIT_LIR_FPRS;
    config.reserved_fpr_scratch = TINYJIT_LIR_RESERVED_FPRS;
    config.fpr_saved_count = TINYJIT_LIR_FSAVED; /* values live across calls (off, see the define) */
    config.reserved_fpr_saved = 0;
    config.tvalue_size = (uint32_t)sizeof(py_TValue);
    config.tvalue_alignment = (uint32_t)_Alignof(py_TValue);
    config.stack_alignment = 16;
    JitRegAllocResult result;
    jit_regalloc_result_init(&result);
    if(lir->use_scratch) jit_regalloc_result_use_scratch(&result, &lir->scratch);
    const bool allocated = jit_graph_color_allocate(lir, &config, &result,
                                                     error, sizeof(error));
    bool applied = false;
    if(allocated) {
        island->stats = result.stats;
        c11__foreach(JitLocation, &result.locations, loc) {
            if(loc->kind == JIT_LOCATION_REGISTER) island->physical_vregs++;
        }
        applied = jit_regalloc_apply(lir, &result, error, sizeof(error));
    }
    jit_regalloc_result_destroy(&result);
    if(!allocated || !applied || !jit_lir_verify(lir, error, sizeof(error))) {
        jit_trace(NULL, "island pc=%d register allocation failed: %s", first, error);
        return false;
    }
    if(!lir_layout_region(island) || !jit_lir_verify(lir, error, sizeof(error))) {
        jit_trace(NULL, "island pc=%d block layout failed: %s", first, error);
        return false;
    }
    return true;
}

/* ------------------------------------------------------------------------ */
/* Multi-block numeric regions                                               */
/* ------------------------------------------------------------------------ */

/*
 * A region extends an island across forward branches and, when it begins at
 * a loop header, around that loop's backedge. It is one multi-block MIR
 * function: register values flow between blocks as SSA values (phis at
 * joins), so type checks and loads done in one block serve the following
 * ones, and register writes stay deferred until an exit, a join that cannot
 * keep the value, or a guard needs them. A loop region checks the registers
 * its body reads before writing once, in a preheader, and then carries them
 * in machine registers around the loop; registers the body always writes
 * before reading travel as their raw py_TValue words, so they need no check
 * and are never written back on the backedge. The backedge polls the fuel
 * like every native loop.
 *
 * A region covers the member PCs of a range. Non-numeric code in between (a
 * call, a `return`) is a hole: it is emitted as ordinary native code, the
 * region exits into it, and control coming back enters through a side entry
 * that reloads the checked registers. Holes never contain loop headers.
 * Interior backward jumps between members only target the first PC, and no
 * profiled loop header other than the first PC is a member. Register
 * bytecode keeps temporaries block-local, so only named locals and canonical
 * stack slots flow across region blocks. Anything the builder cannot keep
 * native ends the region there (it is retried shorter); a region that cannot
 * be built at all falls back to an ordinary island.
 */
#define TINYJIT_REGION_MAX_CODE 192
#define TINYJIT_REGION_MAX_BLOCKS 64
#define TINYJIT_REGION_MAX_GAP 24
/* Region state: the RegVM registers, then one pseudo-register per module
 * global (index nregs + k for global slot k), so globals are hoisted, carried
 * and written back at exits like registers. A region headed by a range loop
 * iterated in registers adds the iterator's state last (range_base + RANGE_*):
 * its current (written back into the iterator at exits), its step, and the
 * count of values it has left (computed at every entry, never written back). */
enum { RANGE_CUR = 0, RANGE_STEP, RANGE_COUNT, TINYJIT_RANGE_STATES };
/* Iterators a region heading loop steps in registers (RANGE_LOAD/STORE imm >> 8). */
enum { RANGE_ITER_RANGE = 0, RANGE_ITER_LIST, RANGE_ITER_TUPLE, RANGE_ITER_DICT, RANGE_ITER_ITEMS };
_Static_assert(RANGE_ITER_RANGE == JIT_IMM_RANGE_KIND_RANGE, "the optimizer recognizes range iterators by this kind");
/* ... plus one slot for the loop's "iterated" flag (RegionBuild::flag_slot). */
#define TINYJIT_REGION_STATE (TINYJIT_MAX_REGS + TINYJIT_REGION_MAX_GLOBALS + TINYJIT_RANGE_STATES + 1)
#define TINYJIT_REGION_SET_WORDS ((TINYJIT_REGION_STATE + 63) / 64)
/* exit_regs entry flag: the low byte is a global slot, not a register. */
#define TINYJIT_EXIT_GLOBAL 0x800u
/* exit_regs entry flag (plain entries only): the value is the current of the
 * range iterator (or the index of a list/tuple iterator, the entry pointer of
 * a dict iterator: RANGE_ITER_* in bits 17-19) in the low-byte register. */
#define TINYJIT_EXIT_RANGE 0x10000u
/* exit_regs entry flags (plain entries only): the value is written only when
 * the loop's "iterated" flag is set (IF_ITERATED: the register is a lazily
 * carried local, see RegionBuild::lazy); the entry carrying that flag's value
 * (FLAG, written nowhere) precedes them. */
#define TINYJIT_EXIT_IF_ITERATED 0x100000u
#define TINYJIT_EXIT_FLAG 0x200000u
/* TINYJIT_EXIT_RANGE entry flag: the value is the current the iteration
 * started from, the entry before it (RANGE_STEP, written nowhere) the step:
 * the stub writes their sum. Body exit states thus never name the advanced
 * current, which lets the optimizer sink the advance to the backedge. */
#define TINYJIT_EXIT_RANGE_ADVANCE 0x400000u
#define TINYJIT_EXIT_RANGE_STEP 0x800000u
/* STORE_REG imm bit: a second operand, the flag; the store happens only when it is set. */
#define TINYJIT_STORE_IF_FLAG 0x10000u
/* ITEM_LOAD imm flag: the operand is a DictEntry* (0: absent, exit). */
#define TINYJIT_ITEM_ENTRY 0x10000u
/* Userdata of list/tuple iterators: after their one slot (the sequence). */
#define TINYJIT_SEQ_ITER_UD ((sljit_sw)(offsetof(PyObject, flex) + sizeof(py_TValue)))
/*
 * Entries materializing a region's virtual objects, after the plain writes:
 * ARG writes its value into run->construct_args[low byte] (kind as usual);
 * BUILD builds virtual plan bits 16-23 from construct_args[bits 24-31...] into
 * the target in the low byte (+ TINYJIT_EXIT_GLOBAL); COPY copies the target
 * named by bits 16-23 (+ TINYJIT_EXIT_COPY_GLOBAL) into the low-byte target.
 */
#define TINYJIT_EXIT_ARG 0x1000u
#define TINYJIT_EXIT_BUILD 0x2000u
#define TINYJIT_EXIT_COPY 0x4000u
#define TINYJIT_EXIT_COPY_GLOBAL 0x8000u
/* Virtual objects one region builds (records) and plans (classes and shapes). */
#define TINYJIT_REGION_MAX_VIRTUALS 64
#define TINYJIT_REGION_LOOP_FREQUENCY 8u
#define TINYJIT_REGION_ENTRY_METHODS 16
/* ITEM_ADDR imm.u32 above the type: guards its region checks on entry. */
#define TINYJIT_ITEM_TYPE_CHECKED 0x10000u
#define TINYJIT_ITEM_VERSION_CHECKED 0x20000u
/* ITEM_ADDR imm bit: the list is operand 1, its object pointer (no register). */
#define TINYJIT_ITEM_POINTER 0x40000u
/* ITEM_ADDR imm bit: operands (index, items pointer, length) from ITEM_DATA / ITEM_LENGTH. */
#define TINYJIT_ITEM_SPLIT 0x80000u
/* ITEM_ADDR/LOAD/STORE: the list's guarded compact storage (0: TValue). */
#define TINYJIT_ITEM_STORAGE_MASK 0x300000u

static uint32_t list_storage_flags(py_Ref value) {
    List* list = py_touserdata(value);
    return list->item_type == tp_bool    ? 0x100000u
           : list->item_type == tp_int   ? 0x200000u
           : list->item_type == tp_float ? 0x300000u
                                         : 0;
}

static py_Type item_storage_type(uint32_t flags) {
    switch(flags & TINYJIT_ITEM_STORAGE_MASK) {
        case 0x100000u: return tp_bool;
        case 0x200000u: return tp_int;
        case 0x300000u: return tp_float;
        default: return 0;
    }
}
/* LOAD_FIELD imm.u64 bit: the object (type, shape) and type_version were checked on entry. */
#define TINYJIT_FIELD_CHECKED (UINT64_C(1) << 48)
/* Loop-carried registers (checked + raw words) left for raw carrying: the
 * allocator has 8 GPRs (6 scratch, 2 callee-saved) and 4 FPRs, and the body
 * needs some for temporaries. */
#define TINYJIT_REGION_RAW_GPRS 6u
/* Locals carried lazily (one machine register each, see RegionBuild::lazy). */
#define TINYJIT_REGION_LAZY_GPRS 4u
#define TINYJIT_REGION_RAW_FPRS 3u
/* GUARDED_REG immediates of unchecked raw loads (no py_Type has these values).
 * A raw register is its first two words (header and payload). The third word
 * of a py_TValue is only used by wide payloads; region writes (ints, floats,
 * bools) never touch it, so while a register still holds its entry value its
 * third word in memory is the original one and two words restore it fully. */
#define TINYJIT_RAW_WORD0 0x10000u
#define TINYJIT_RAW_WORD1 0x10001u
/* LOAD_SLOT immediate: copy the whole value into register aux >> 8 (no result). */
#define TINYJIT_COPY_SLOT 0x10003u
/* RT_VOBJ: an instance the region has not allocated (ival: its record in
 * RegionBuild::vrec); `pending` while no memory holds it. RT_COPY (always
 * pending): a register MOVE made a copy of register `ival`, whose memory holds
 * the value; the copy is only written when observed (region_unshare() writes
 * it before the source changes). */
enum { RT_NONE = 0, RT_INT, RT_FLOAT, RT_BOOL, RT_RAW, RT_VOBJ, RT_COPY, RT_CONFLICT = 0xFF };

typedef struct RegionReg {
    JitValueId ival; /* RT_INT/RT_BOOL value (INVALID: an int known only in memory); RT_RAW: header word */
    JitValueId fval; /* RT_FLOAT value, the F64 view of an int; RT_RAW: payload word */
    uint8_t type;
    bool pending;    /* memory is stale: the value above is the register's content */
    uint8_t raw;     /* RT_RAW: payload class RT_INT/RT_BOOL (GPR) or RT_FLOAT (FPR) */
    bool carried;    /* a lazily carried local not yet written this iteration: the
                        value is only real once the loop has iterated (flag_slot) */
} RegionReg;

enum { TERM_FALL = 0, TERM_JUMP, TERM_BRANCH };

typedef struct RegionBlock {
    int start, end;
    int branch_pc;    /* PC of the terminating instruction */
    JitBlockId mir;
    JitBlockId tail;  /* the MIR block its code ends in (an inlined callee may branch) */
    RegionReg* out;   /* state before the terminator */
    uint8_t term;
    int succ[2];      /* successor PCs: [0] jump/fall-through/taken when cond, [1] otherwise */
    JitValueId cond;
    uint64_t flush[2][TINYJIT_REGION_SET_WORDS]; /* registers to write on each outgoing edge */
} RegionBlock;

/* PHI_FRESH / PHI_FIELD0 + i: a carried virtual object's flag and fields.
 * PHI_JOIN_FRESH: an object some paths into a join built and others did not
 * (0 from the predecessor blocks in `built`, 1 from the others). */
enum { PHI_VALUE = 0, PHI_RAW_HEADER, PHI_RAW_PAYLOAD, PHI_FRESH, PHI_FIELD0, PHI_JOIN_FRESH = 0xF0 };

/* A phi joining the two arms of a branch inside an inlined callee
 * (callee_fork): its inputs by predecessor, set once the CFG is final. */
#define TINYJIT_CALLEE_PREDS 8
typedef struct CalleePhi {
    JitInstId inst;
    JitBlockId join;
    int count;
    JitBlockId from[TINYJIT_CALLEE_PREDS];
    JitValueId value[TINYJIT_CALLEE_PREDS];
} CalleePhi;

typedef struct RegionPhi {
    int block;
    unsigned reg;
    uint8_t part;     /* PHI_* */
    bool floating;    /* PHI_VALUE: carries fval */
    JitInstId inst;
    uint32_t capacity;
    uint64_t built;   /* PHI_JOIN_FRESH */
} RegionPhi;

typedef struct RegionBuild {
    FrontendArena scratch;
    FrontendArena* arena;
    const RegCode* code;
    const CodeObject* source;
    const bool* entry;
    const uint8_t* kind;
    const JitEaResult* ea;
    int first, last;
    bool member[TINYJIT_REGION_MAX_CODE];
    JitRegion* region;
    JitBuilder* builder;
    RegionBlock blocks[TINYJIT_REGION_MAX_BLOCKS];
    int block_count;
    int8_t block_at[TINYJIT_REGION_MAX_CODE];
    /* Side entries: members reached from holes or from outside the range. */
    int side_pc[TINYJIT_REGION_MAX_BLOCKS];
    JitBlockId side_mir[TINYJIT_REGION_MAX_BLOCKS];
    RegionReg* side_out[TINYJIT_REGION_MAX_BLOCKS];
    int side_count;
    unsigned nstate;                  /* nregs + global_count */
    RegionReg st[TINYJIT_REGION_STATE];
    RegionReg pre[TINYJIT_REGION_STATE];
    uint8_t hoist[TINYJIT_REGION_STATE];  /* RT_INT/RT_FLOAT: checked once in the preheader */
    /* Hoisted locals the loop body writes on every iteration before anything
     * reads them (in its first block): entered as the frame's raw payload
     * word, unchecked (the value is dead until written), carried by the header
     * phi like a hoisted one and never stored each iteration. An exit before
     * the iteration's write stores the carried value only when the loop has
     * iterated (the "iterated" flag in state slot flag_slot: a header phi of
     * 0 from the entry and 1 from every backedge), since the first time
     * round the frame still holds whatever the local was. */
    bool lazy[TINYJIT_REGION_STATE];
    int flag_slot;
    uint8_t raw[TINYJIT_REGION_STATE];    /* RT_INT/RT_BOOL/RT_FLOAT: carried as raw words */
    bool written[TINYJIT_REGION_STATE];   /* written somewhere in the region */
    bool in_loop[TINYJIT_REGION_MAX_BLOCKS]; /* the block reaches a backedge */
    bool header_dead[TINYJIT_MAX_REGS];   /* locals dead at the loop header (region_header_liveness) */
    int loop_side_entries;            /* side entries into in_loop blocks */
    bool excluded[TINYJIT_REGION_STATE];  /* never hoist or carry (a previous attempt conflicted) */
    bool loop;
    /* Inner loops: a header block h > 0 is reached by backedges from blocks
     * up to inner_end[h]; the registers its loop writes are carried through
     * phis at h (unless inner_excluded), the others stay as they arrive. */
    bool inner_header[TINYJIT_REGION_MAX_BLOCKS];
    int inner_end[TINYJIT_REGION_MAX_BLOCKS];
    uint8_t loop_depth[TINYJIT_REGION_MAX_BLOCKS];
    uint64_t inner_written[TINYJIT_REGION_MAX_BLOCKS][TINYJIT_REGION_SET_WORDS];
    RegionReg* header_in[TINYJIT_REGION_MAX_BLOCKS]; /* state at an inner header */
    uint64_t inner_live[TINYJIT_REGION_MAX_BLOCKS][TINYJIT_REGION_SET_WORDS]; /* read before written in its loop */
    uint64_t block_def[TINYJIT_REGION_MAX_BLOCKS][TINYJIT_REGION_SET_WORDS];
    uint8_t entry_type[TINYJIT_REGION_STATE]; /* RT_INT/RT_FLOAT a side entry may load the register as */
    bool inner_excluded[TINYJIT_REGION_STATE];
    bool phi_here[TINYJIT_REGION_STATE];  /* region_merge() made a phi for the register */
    int inner_conflict;
    JitValueId dummy;
    JitValueId header_word[RT_RAW];   /* constant first words of int/float/bool values */
    c11_vector phis;        /* RegionPhi */
    c11_vector callee_phis; /* CalleePhi */
    c11_vector mir_src;     /* int per MIR block: region block leaving through it, -1 preheader,
                               -2 none, -3 - k side entry k */
    c11_vector exit_regs;   /* uint32_t */
    c11_vector exit_offset; /* uint32_t */
    uint32_t deferred;
    uint32_t hoisted;
    uint32_t carried;
    int cut;
    int conflict;
    /* Module globals accessed in place (slot k: data.globals[k]), and the
     * fields and constructions the region's ops index. */
    py_Name global_name[TINYJIT_REGION_MAX_GLOBALS];
    bool global_nonlocal[TINYJIT_REGION_MAX_GLOBALS];
    int global_count;
    TinyRegionData data;
    /* Inlined calls: call_of[start - first] is the CALL of the window starting
     * there; call_decl is the callee at both PCs. window_start >= 0 while
     * inside a window: exits there resume at its start. */
    int16_t call_of[TINYJIT_REGION_MAX_CODE];
    FuncDecl* call_decl[TINYJIT_REGION_MAX_CODE];
    int window_start, window_call;
    uint32_t inline_frame;  /* registers of the largest inlined callee; 0: none */
    uint32_t inlined_calls;
    /* Virtual objects (RT_VOBJ states name a record). */
    struct RegionVirtual {
        uint8_t plan;          /* data.vplans index */
        uint8_t ftype[TINYJIT_VIRTUAL_FIELDS];
        JitValueId field[TINYJIT_VIRTUAL_FIELDS];
        /* Carried across iterations (loop header): `fresh` is 0 while the
         * object is still the one memory of `home` holds from before the loop
         * (nothing to build); built objects have no flag (JIT_INVALID_VALUE).
         * `opaque`: the fields are not known (not read before written). */
        JitValueId fresh;
        int16_t home;
        bool opaque;
    } vrec[TINYJIT_REGION_MAX_VIRTUALS];
    int vrec_count;
    uint32_t virtuals_made, virtuals_built, virtuals_carried;
    bool overflow;          /* an exit needed more materialization scratch than there is */
    /* Virtual objects carried by loop header phis: vcarry[reg] = vplan + 1. */
    uint8_t vcarry[TINYJIT_REGION_STATE];
    py_Type vcarry_type[TINYJIT_REGION_STATE]; /* its class (plans are renumbered per attempt) */
    uint8_t vcarry_count[TINYJIT_REGION_STATE]; /* a list or tuple's length */
    bool vcarry_live[TINYJIT_REGION_STATE];
    uint8_t vcarry_ftype[TINYJIT_REGION_STATE][TINYJIT_VIRTUAL_FIELDS];
    uint64_t header_live[TINYJIT_REGION_SET_WORDS]; /* read before written in the loop */
    bool retry;             /* new carried objects found: build again */
    JitValueId one;
    /* An iterator loop at `first` iterated in registers: FOR_* on range_reg
     * (-1: none), its state at range_base + RANGE_*. range_cur is the value
     * the header produces; range_state resumes before the iteration. */
    int range_reg;
    unsigned range_base;
    /* What it iterates: RANGE_ITER_RANGE (current, step, count left) or a
     * list/tuple (RANGE_CUR the index, RANGE_STEP the items, RANGE_COUNT the
     * length), or a dict (RANGE_CUR the entry pointer, RANGE_STEP the key/value
     * offset, RANGE_COUNT the end pointer). Storage stays valid while no
     * Python code runs and there are no holes in the loop. */
    uint8_t range_kind;
    uint32_t range_storage;   /* compact list storage guarded by RANGE_LOAD */
    unsigned range_item_dead; /* region_iter_target_dead() */
    /* The local the MOVE after FOR_RANGE names, written nowhere else in the
     * loop: its value is the range current, so it is not stored on every
     * iteration but recomputed (current - step) when the loop ends
     * (RANGE_VAR_SYNC); exits inside the body carry it as a pending value. */
    unsigned range_var;
    bool range_off;         /* a previous attempt could not iterate it in registers */
    JitValueId range_cur;
    JitValueId range_next; /* the advanced current of a range loop (RANGE kind) in the body, or INVALID */
    JitValueId range_step; /* its step, as the header holds it */
    JitStateId range_state;
    /* Registers a backedge brought back as one numeric type: carried by a
     * typed header phi on the next attempt (the pre-pass saw no type). */
    uint8_t promote[TINYJIT_REGION_STATE];
    /* Method checks done once per entry instead of at every call: their
     * receivers are locals the region never writes, and no Python code runs
     * inside (no_python), so no class, shape or cache changes in between.
     * entry_check/side_check: the blocks after each entry that hold them. */
    bool no_python;
    bool entry_version;     /* a type_version check at each entry (builtin methods relied on) */
    int entry_method_count;
    int entry_method_pc[TINYJIT_REGION_ENTRY_METHODS];
    unsigned entry_method_reg[TINYJIT_REGION_ENTRY_METHODS];
    /* Containers of list/tuple indexing (ITEM_ADDR) the region never writes:
     * their exact type is checked once per entry too. */
    int entry_item_count;
    unsigned entry_item_reg[TINYJIT_REGION_ENTRY_METHODS];
    py_Type entry_item_type[TINYJIT_REGION_ENTRY_METHODS];
    /* Instances whose fields the region reads, in registers it never writes:
     * their type and shape are checked once per entry (by the field read
     * entry_object_field[i], a data.fields index), not at every read. */
    int entry_object_count;
    unsigned entry_object_reg[TINYJIT_REGION_ENTRY_METHODS];
    int entry_object_field[TINYJIT_REGION_ENTRY_METHODS];
    JitBlockId entry_check;
    JitBlockId side_check[TINYJIT_REGION_MAX_BLOCKS];
    bool body_store;        /* building a block of the loop that reaches its backedge */
    /* The last dict probe (region_dict_find): valid in its block and in blocks
     * only it reaches, until the dict's or key's register changes. */
    struct RegionDictCache {
        bool valid;
        unsigned container, key_reg;
        JitValueId key_value, entry;
    } dict_cache;
    int dict_cache_block;
    int cur_block;          /* the block being built */
} RegionBuild;

static JitValueId region_item_addr_split(RegionBuild* rb, JitValueId index, JitValueId object, JitImmediate type,
                                         uint32_t reg, JitStateId state);

typedef struct RegionVirtual RegionVirtual;

static bool rset_test(const uint64_t* set, unsigned i) { return ((set[i >> 6] >> (i & 63u)) & 1u) != 0; }
static void rset_add(uint64_t* set, unsigned i) { set[i >> 6] |= UINT64_C(1) << (i & 63u); }


/* Every relative control transfer of `pc` (both edges of a compare-branch). */
static int branch_targets(const RegCode* code, int pc, int targets[2]) {
    const RegBytecode inst = c11__getitem(RegBytecode, &code->code, pc);
    switch(RBC_OP(inst)) {
        case RBC_FOR_ITER: case RBC_FOR_GENERATOR: case RBC_FOR_ARRAY2D: case RBC_FOR_LIST:
        case RBC_FOR_TUPLE: case RBC_FOR_DICT: case RBC_FOR_DICT_UNPACK: case RBC_FOR_UNPACK: case RBC_FOR_RANGE: case RBC_FOR_STR:
        case RBC_JUMP: case RBC_JUMP_IF_FALSE: case RBC_JUMP_IF_TRUE:
        case RBC_JUMP_IF_TRUE_OR_POP: case RBC_JUMP_IF_FALSE_OR_POP:
        case RBC_SHORTCUT_IF_FALSE_OR_POP: case RBC_JUMP_IF_NOT_MATCH:
        case RBC_BEGIN_TRY: case RBC_END_ASYNC_FOR:
            targets[0] = pc + RBC_SBX(inst);
            return 1;
        case RBC_CMP_BRANCH: case RBC_CMP_I8_BRANCH: {
            if(pc + 1 >= code->code.length) return 0;
            const RegBytecode ext = c11__getitem(RegBytecode, &code->code, pc + 1);
            targets[0] = pc + 1 + RBC_SBX(ext);
            targets[1] = pc + 2 + RBC_A(ext);
            return 2;
        }
        default: return 0;
    }
}

static int instruction_width(const RegCode* code, int pc) {
    const RegOpcode op = RBC_OP(c11__getitem(RegBytecode, &code->code, pc));
    return op == RBC_CMP_BRANCH || op == RBC_CMP_I8_BRANCH ? 2 : 1;
}

/* Can execution continue at the next instruction? */
static bool falls_through(RegOpcode op) {
    switch(op) {
        case RBC_JUMP: case RBC_RETURN: case RBC_RETURN_NONE: case RBC_RAISE: case RBC_RE_RAISE:
            return false;
        default: return true;
    }
}

/*
 * The registers the instruction at `pc` reads and writes, as bitsets
 * TINYJIT_MAX_REGS wide, for the liveness of locals across a loop
 * (region_header_liveness). Reads are over-approximated and writes
 * under-approximated, which keeps that liveness conservative: an instruction
 * whose operands are not modelled reads every register (`reads_all`), one
 * with a register window (calls, builders) reads from the window's base up.
 */
static void instruction_registers(const RegCode* code, int pc, uint64_t reads[4], uint64_t writes[4],
                                  bool* reads_all) {
    const RegBytecode inst = c11__getitem(RegBytecode, &code->code, pc);
    const RegOpcode op = RBC_OP(inst);
    const unsigned a = RBC_A(inst), b = RBC_B(inst), c = RBC_C(inst), nregs = (unsigned)code->nregs;
    memset(reads, 0, 4 * sizeof(uint64_t));
    memset(writes, 0, 4 * sizeof(uint64_t));
    *reads_all = false;
#define READ(r) do { if((r) < nregs && (r) < TINYJIT_MAX_REGS) rset_add(reads, (r)); } while(0)
#define WRITE(r) do { if((r) < nregs && (r) < TINYJIT_MAX_REGS) rset_add(writes, (r)); } while(0)
    if(is_island_op(op) || op == RBC_TRUEDIV || op == RBC_POW || op == RBC_IS || op == RBC_IS_NOT ||
       op == RBC_CONTAINS || op == RBC_NOT_CONTAINS) {
        READ(b);
        if(!is_arith_i8(op) && !is_compare_i8(op)) READ(c);
        WRITE(a);
    } else {
        switch(op) {
            case RBC_NOP: case RBC_JUMP: case RBC_RETURN_NONE: break;
            case RBC_MOVE: case RBC_NOT: case RBC_NEG: case RBC_INVERT: READ(b); WRITE(a); break;
            case RBC_LOAD_BOOL:
                if(c != 0) READ(c - 1u); /* a guard reads the local before it */
                WRITE(a);
                break;
            case RBC_LOAD_I16: case RBC_LOAD_CONST: case RBC_LOAD_NONE: case RBC_LOAD_NIL: case RBC_LOAD_ELLIPSIS:
            case RBC_LOAD_GLOBAL: case RBC_LOAD_GLOBAL_IC: case RBC_LOAD_GLOBAL_CALL_IC:
            case RBC_LOAD_NONLOCAL: case RBC_LOAD_NONLOCAL_IC: case RBC_LOAD_NONLOCAL_CALL_IC:
            case RBC_LOAD_FUNCTION:
                WRITE(a);
                break;
            case RBC_LOAD_SUBSCR: case RBC_LOAD_SUBSCR_OP: case RBC_LOAD_SUBSCR_BRANCH:
                READ(b); READ(c); WRITE(a);
                break;
            case RBC_LOAD_ATTR: case RBC_LOAD_ATTR_IC: case RBC_LOAD_ATTR_OP_IC: case RBC_LOAD_ATTR_BRANCH_IC:
            case RBC_FORMAT_STRING: /* read and replace A */
            case RBC_STORE_GLOBAL: case RBC_CHECK_BOUND: case RBC_RETURN: case RBC_RAISE:
            case RBC_JUMP_IF_TRUE: case RBC_JUMP_IF_FALSE: case RBC_JUMP_IF_TRUE_OR_POP: case RBC_JUMP_IF_FALSE_OR_POP:
            case RBC_CMP_I8_BRANCH:
            /* The item (A + 1) is written only when the loop goes on. */
            case RBC_FOR_ITER: case RBC_FOR_RANGE: case RBC_FOR_LIST: case RBC_FOR_TUPLE: case RBC_FOR_DICT:
            case RBC_FOR_STR: case RBC_FOR_GENERATOR: case RBC_FOR_ARRAY2D: case RBC_FOR_UNPACK: case RBC_FOR_DICT_UNPACK:
                READ(a);
                break;
            case RBC_CMP_BRANCH: case RBC_LIST_APPEND: READ(a); READ(b); break;
            case RBC_STORE_SUBSCR: READ(a); READ(b); READ(c); break;
            case RBC_GET_ITER: READ(b); break;
            case RBC_UNPACK_SEQUENCE:
                READ(b);
                for(unsigned i = 0; i < c; i++) WRITE(a + i);
                break;
            case RBC_CALL: case RBC_CALL_IC: case RBC_CALL_VARGS:
            case RBC_BUILD_TUPLE: case RBC_BUILD_LIST: case RBC_BUILD_DICT: case RBC_BUILD_SET: case RBC_BUILD_STRING:
            case RBC_BUILD_SLICE: {
                const unsigned base = op == RBC_CALL || op == RBC_CALL_IC || op == RBC_CALL_VARGS ? a : b;
                for(unsigned r = base; r < nregs && r < TINYJIT_MAX_REGS; r++) READ(r);
                break;
            }
            default: *reads_all = true; break;
        }
    }
#undef READ
#undef WRITE
}

/*
 * Locals dead at a loop region's header (RegionBuild::header_dead): written
 * before read on every path from it, the loop's exits included (an exit
 * resumes the interpreter at a bytecode PC, whose liveness this is), so not
 * read after the loop either. Such a local written in the body need not reach
 * the frame when written (region_write) or at the backedge (region_edge):
 * only a side exit taken while its value is pending writes it (the resume
 * state). Backward liveness over the whole function (instruction_registers);
 * the JIT never sees code with exception handlers or suspension
 * (RegCode::no_jit), so every edge is a branch or a fall-through.
 */
static void region_header_liveness(RegionBuild* rb) {
    memset(rb->header_dead, 0, sizeof(rb->header_dead));
    const RegCode* code = rb->code;
    const int length = code->code.length;
    if(!rb->loop || length <= 0 || length > TINYJIT_MAX_CODE || code->nregs > TINYJIT_MAX_REGS ||
       rb->first < 0 || rb->first >= length)
        return;
    uint64_t(*live)[4] = calloc((size_t)length, sizeof(*live));
    int* starts = malloc(sizeof(int) * (size_t)length);
    if(live == NULL || starts == NULL) {
        free(live);
        free(starts);
        return;
    }
    int count = 0;
    for(int pc = 0; pc < length; pc += instruction_width(code, pc)) starts[count++] = pc;
    for(bool changed = true; changed;) {
        changed = false;
        for(int i = count - 1; i >= 0; i--) {
            const int pc = starts[i];
            const RegOpcode op = RBC_OP(c11__getitem(RegBytecode, &code->code, pc));
            const int width = instruction_width(code, pc);
            uint64_t out[4] = {0}, reads[4], writes[4], in[4];
            if(falls_through(op) && pc + width < length)
                for(int w = 0; w < 4; w++) out[w] |= live[pc + width][w];
            int targets[2];
            const int ntargets = branch_targets(code, pc, targets);
            for(int k = 0; k < ntargets; k++) {
                if(targets[k] < 0 || targets[k] >= length) continue;
                for(int w = 0; w < 4; w++) out[w] |= live[targets[k]][w];
            }
            bool reads_all;
            instruction_registers(code, pc, reads, writes, &reads_all);
            for(int w = 0; w < 4; w++) in[w] = reads_all ? ~UINT64_C(0) : (reads[w] | (out[w] & ~writes[w]));
            if(memcmp(in, live[pc], sizeof(in)) != 0) {
                memcpy(live[pc], in, sizeof(in));
                changed = true;
            }
        }
    }
    for(unsigned reg = 0; reg < (unsigned)code->temp_base && reg < (unsigned)code->nregs; reg++)
        rb->header_dead[reg] = !rset_test(live[rb->first], reg);
    free(live);
    free(starts);
}

/* Inner loop headers: profiled headers and targets of backward jumps. */
static uint8_t* region_loop_targets(const RegCode* code, FrontendArena* arena) {
    uint8_t* targets = FrontendArena__calloc(arena, (size_t)code->code.length, 1);
    if(targets == NULL) return NULL;
    for(int pc = 0; pc < code->code.length; pc += instruction_width(code, pc)) {
        int t[2];
        const int count = branch_targets(code, pc, t);
        for(int i = 0; i < count; i++)
            if(t[i] >= 0 && t[i] <= pc && t[i] < code->code.length) targets[t[i]] = 1;
    }
    c11__foreach(RegLoopProfile, &code->loop_profiles, loop) {
        if(loop->header_pc >= 0 && loop->header_pc < code->code.length) targets[loop->header_pc] = 1;
    }
    return targets;
}

/* Profiled operand types of a compare-branch that a region may compare natively. */
static bool region_compare_types(const RegCode* code, int pc, py_Type types[2]) {
    const RegProfileSite* site = RegProfile__site(code, pc);
    uint32_t pair = 0;
    if(site == NULL || site->types.first_count == 0 ||
       RegProfile__type_pair_confidence_16(&site->types, &pair) < 0xC000u)
        return false;
    types[0] = (py_Type)(pair & 0xFFFFu);
    types[1] = (py_Type)(pair >> 16);
    return (types[0] == tp_int || types[0] == tp_float) && (types[1] == tp_int || types[1] == tp_float);
}

/* The profiled exact operand type of a NEG whose __neg__ is still the
 * canonical one (int or float), or 0. */
static py_Type region_neg_type(const RegCode* code, int pc) {
    const RegProfileSite* site = RegProfile__site(code, pc);
    uint32_t pair = 0;
    if(site == NULL || site->types.first_count == 0 ||
       RegProfile__type_pair_confidence_16(&site->types, &pair) < 0xC000u)
        return 0;
    const py_Type type = (py_Type)(pair & 0xFFFFu);
    if(type != tp_int && type != tp_float) return 0;
    py_ItemRef method = tinypy_tpfindmagic(tinypy_typeinfo(type), __neg__);
    if(method == NULL || method->type != tp_nativefunc ||
       method->_cfunc != (type == tp_int ? tinypy_int__neg__ : tinypy_float__neg__))
        return 0;
    return type;
}

/* `for k, v in d.items()` at `pc`: the dict step writes key and value straight
 * into the targets of the UNPACK_SEQUENCE that follows (as the interpreter's
 * fused step does), which then does nothing. */
static bool region_dict_items_unpack(const RegCode* code, int pc) {
    const RegBytecode word = c11__getitem(RegBytecode, &code->code, pc);
    if((RBC_OP(word) != RBC_FOR_DICT && RBC_OP(word) != RBC_FOR_DICT_UNPACK) || pc + 1 >= code->code.length) return false;
    const RegBytecode next = c11__getitem(RegBytecode, &code->code, pc + 1);
    return RBC_OP(next) == RBC_UNPACK_SEQUENCE && RBC_B(next) == RBC_A(word) + 1u && RBC_C(next) == 2 &&
           RBC_A(next) + 1u < (unsigned)code->nregs;
}

static _Thread_local const py_Frame* tinyjit_compile_frame; /* defined below */

/* The frame being compiled holds, in `reg`, an exact list iterator over a
 * list: FOR_UNPACK may then head a region iterated in registers like FOR_LIST. */
static bool frame_list_iterator(const RegCode* code, const CodeObject* source, unsigned reg, uint32_t* storage) {
    const py_Frame* frame = tinyjit_compile_frame;
    if(frame == NULL || frame->co != source || frame->locals == NULL || frame->is_locals_special ||
       reg >= (unsigned)code->nregs || frame->locals[reg].type != tp_list_iterator)
        return false;
    PyObject* iterator = frame->locals[reg]._obj;
    if(iterator->slots != 1 || PyObject__slots(iterator)[0].type != tp_list) return false;
    if(storage != NULL) *storage = list_storage_flags(PyObject__slots(iterator));
    return true;
}

/* The FOR_UNPACK at `pc` only ever stepped (regvm.c reg_iter_identity) a list
 * iterator: `storage` gets the list's compact storage flags (ir.h). */
static bool profile_list_iterator(const RegCode* code, int pc, uint32_t* storage) {
    const RegProfileSite* site = RegProfile__site(code, pc);
    if(site == NULL || site->shapes.first.count == 0 || site->shapes.second.count != 0 ||
       site->shapes.other_count != 0 || site->shapes.first.type != tp_list_iterator ||
       (site->shapes.first.shape & 0x10000u) == 0)
        return false;
    if(storage != NULL) {
        const py_Type item = (py_Type)(site->shapes.first.shape & 0xFFFFu);
        *storage = item == tp_bool ? 0x100000u : item == tp_int ? 0x200000u : item == tp_float ? 0x300000u : 0;
    }
    return true;
}

/* The FOR_UNPACK at `pc` steps a list iterator: by profile, else in the frame
 * being compiled (the region's range load guards the iterator type anyway). */
static bool region_list_iterator(const RegCode* code, const CodeObject* source, int pc, unsigned reg,
                                 uint32_t* storage) {
    return profile_list_iterator(code, pc, storage) || frame_list_iterator(code, source, reg, storage);
}

/* UNPACK_SEQUENCE A, B, C at `pc` whose source the interpreter only ever saw
 * (regvm.c reg_unpack_identity) as a tuple of C slots or a list of C items
 * that are not bools: `imm` is the UNPACK_CHECK immediate (ir.h). */
static bool profile_unpack_imm(const RegCode* code, int pc, uint32_t* imm) {
    const RegBytecode word = c11__getitem(RegBytecode, &code->code, pc);
    const unsigned a = RBC_A(word), b = RBC_B(word), n = RBC_C(word), nregs = (unsigned)code->nregs;
    if(RBC_OP(word) != RBC_UNPACK_SEQUENCE || n == 0 || n > 8 || a + n > nregs || b >= nregs) return false;
    const RegProfileSite* site = RegProfile__site(code, pc);
    if(site == NULL || site->shapes.first.count == 0 || site->shapes.second.count != 0 ||
       site->shapes.other_count != 0)
        return false;
    const RegShapeObservation* seen = &site->shapes.first;
    if((seen->shape & 0xFFFFu) != n) return false;
    if(seen->type == tp_tuple) {
        *imm = (uint32_t)tp_tuple | (n << 24);
        return true;
    }
    if(seen->type == tp_list) {
        const py_Type item = (py_Type)(seen->shape >> 16);
        const uint32_t storage = item == tp_bool    ? 0x100000u
                                 : item == tp_int   ? 0x200000u
                                 : item == tp_float ? 0x300000u
                                                    : 0;
        if(storage == 0x100000u) return false; /* bool storage: the interpreter unpacks */
        *imm = (uint32_t)tp_list | storage | (n << 24);
        return true;
    }
    return false;
}

/* UNPACK_SEQUENCE A, B, C whose source is (by profile, else in the frame being
 * compiled) a tuple of C slots or a list of C items (not bools): the region
 * unpacks it in place (region_unpack); `imm` is the UNPACK_CHECK immediate. */
static bool region_unpack_site(const RegCode* code, const CodeObject* source, int pc, uint32_t* imm) {
    if(profile_unpack_imm(code, pc, imm)) return true;
    const RegBytecode word = c11__getitem(RegBytecode, &code->code, pc);
    const unsigned a = RBC_A(word), b = RBC_B(word), n = RBC_C(word), nregs = (unsigned)code->nregs;
    const py_Frame* frame = tinyjit_compile_frame;
    if(n == 0 || n > 8 || a + n > nregs || b >= nregs || frame == NULL || frame->co != source ||
       frame->locals == NULL || frame->is_locals_special)
        return false;
    py_Ref value = &frame->locals[b];
    if(value->type == tp_tuple) {
        if(py_tuple_len(value) != (int)n) return false;
        *imm = (uint32_t)tp_tuple | (n << 24);
        return true;
    }
    if(value->type == tp_list) {
        if(py_list_len(value) != (int)n) return false;
        const uint32_t storage = list_storage_flags(value);
        if(storage == 0x100000u) return false; /* bool storage: the interpreter unpacks */
        *imm = (uint32_t)tp_list | storage | (n << 24);
        return true;
    }
    return false;
}

static bool is_region_for(RegOpcode op) {
    return op == RBC_FOR_ITER || op == RBC_FOR_RANGE || op == RBC_FOR_LIST || op == RBC_FOR_TUPLE ||
           op == RBC_FOR_UNPACK;
}

static bool is_region_global_load(RegOpcode op) {
    return op == RBC_LOAD_GLOBAL || op == RBC_LOAD_GLOBAL_IC || op == RBC_LOAD_GLOBAL_CALL_IC ||
           op == RBC_LOAD_NONLOCAL || op == RBC_LOAD_NONLOCAL_IC || op == RBC_LOAD_NONLOCAL_CALL_IC;
}

static bool is_region_global(RegOpcode op) { return is_region_global_load(op) || op == RBC_STORE_GLOBAL; }

/*
 * The module namespace of the global that the LOAD_GLOBAL / LOAD_NONLOCAL /
 * STORE_GLOBAL at `pc` names, when it holds the name now (`value`: its current
 * value), else NULL. The namespace is the one the site's cache was filled for;
 * a site that never ran (a cold branch) uses the one every other global cache
 * of the code agrees on. Region entries check it by identity anyway.
 */
static NameDict* region_global_dict(const RegCode* code, const CodeObject* source, int pc,
                                    const py_TValue** value) {
    const RegBytecode word = c11__getitem(RegBytecode, &code->code, pc);
    if(!is_region_global(RBC_OP(word)) || RBC_BX(word) >= (unsigned)source->names.length) return NULL;
    const uint16_t index = site_cache_index(code, pc);
    NameDict* dict = NULL;
    if(index != REG_IC_NONE && index < (uint32_t)code->inline_caches.length) {
        const RegInlineCache* cache = c11__at(RegInlineCache, &code->inline_caches, index);
        if(cache->kind == REG_IC_KIND_GLOBAL && cache->guard0 != 0) dict = (NameDict*)cache->guard0;
    }
    if(dict == NULL) {
        c11__foreach(RegInlineCache, &code->inline_caches, cache) {
            if(cache->kind != REG_IC_KIND_GLOBAL || cache->guard0 == 0) continue;
            if(dict != NULL && dict != (NameDict*)cache->guard0) return NULL;
            dict = (NameDict*)cache->guard0;
        }
        if(dict == NULL) return NULL;
    }
    const int slot = NameDict__find_index(dict, c11__getitem(py_Name, &source->names, RBC_BX(word)));
    if(slot < 0) return NULL;
    if(value != NULL) *value = &dict->items[slot].value;
    return dict;
}

/* RT_INT/RT_FLOAT: what a region global load at `pc` speculates it reads (its current value). */
static uint8_t region_global_type(const RegCode* code, const CodeObject* source, int pc) {
    const py_TValue* value;
    if(region_global_dict(code, source, pc, &value) == NULL) return RT_NONE;
    return value->type == tp_int ? RT_INT : value->type == tp_float ? RT_FLOAT : RT_NONE;
}

/*
 * Python calls inlined into a region. The call window runs from the
 * instruction that loads the callable into R[A] (start) to CALL A: a global or
 * nonlocal function (then LOAD_NIL A + 1), LOAD_METHOD of a method or a
 * global class (a construction), then the argument computations, which only
 * write the window's own registers and are pure. An operator on an instance
 * whose class defines it in Python is a window of its own. Every exit inside a
 * window resumes the interpreter at its start, so it redoes the whole call:
 * the callee must be pure as well, apart from constructing new objects
 * (unobservable until returned): straight-line arithmetic on numbers and
 * fields of its object parameters (region_callee).
 */
#define TINYJIT_REGION_CALL_WINDOW 16
#define TINYJIT_REGION_CALLEE_CODE 64 /* at most 64: RegionCallPlan::reached */
#define TINYJIT_REGION_CALLEE_FIELDS 8

enum { CALL_FUNCTION = 0, CALL_METHOD, CALL_DUNDER, CALL_CONSTRUCT };
/* Abstract values of an inlined callee's registers. */
enum { CV_UNDEF = 0, CV_PARAM, CV_NUM, CV_REF, CV_CLASS, CV_NIL, CV_BUILT, CV_LIST };
/* CalleeVal arrays hold one entry more: CALLEE_WROTE's kind is nonzero once
 * the path has written the heap (an exit then would run the call twice). */
#define CALLEE_WROTE TINYJIT_MIR_INLINE_REGS
#define CALLEE_VALS (TINYJIT_MIR_INLINE_REGS + 1)
/* RegionCallPlan::mode of a LOAD_ATTR reading a list (a CV_LIST: its object pointer). */
#define CALLEE_LIST_FIELD 0x80

typedef struct RegionCallPlan {
    uint8_t kind;
    FuncDecl* decl;           /* the callee; CONSTRUCT: the class's __init__ */
    const RegCode* callee;    /* NULL for CONSTRUCT */
    int start, call;          /* the window [start, call] in the caller */
    unsigned dst;             /* caller register receiving the result */
    int nparams;
    unsigned param_reg[TINYJIT_MIR_INLINE_REGS];  /* caller register holding callee parameter i */
    uint8_t param_kind[TINYJIT_MIR_INLINE_REGS];  /* CV_UNDEF (unused), CV_NUM or CV_REF */
    uint8_t param_type[TINYJIT_MIR_INLINE_REGS];  /* CV_NUM: RT_INT or RT_FLOAT */
    uint8_t mode[TINYJIT_REGION_CALLEE_CODE];     /* arithmetic: 1 in F64; LOAD_ATTR: the field's RT type */
    uint8_t field_of[TINYJIT_REGION_CALLEE_CODE]; /* LOAD_ATTR: index into fields */
    TinyRegionField fields[TINYJIT_REGION_CALLEE_FIELDS];
    int field_count;
    uint8_t result;           /* CV_NUM, CV_BUILT, CV_REF, or CV_UNDEF: None */
    uint8_t result_type;      /* CV_NUM: RT type */
    py_Type types[2];         /* DUNDER: the exact left operand type (types[0]) */
    py_Type klass;            /* the class constructed (CONSTRUCT, or by the callee) */
    py_Name class_name;       /* the callee's global naming it (0: none) */
    NameDict* class_dict;     /* the namespace holding it */
    FuncDecl* init;           /* its __init__ */
    /* Build: the result (CV_NUM value, or CV_REF caller register to copy). */
    JitValueId result_value;
    unsigned result_reg;
    /* The calling code (its frame, while a loop compiles, gives evidence). */
    const RegCode* caller;
    const CodeObject* caller_source;
    /* Branches become blocks (an arm reads memory or writes): else both arms
     * run and a select joins them. */
    bool cfg;
    uint64_t reached; /* callee_dag: the blocks (by first PC) planning reached */
    uint8_t item_type[TINYJIT_REGION_CALLEE_FIELDS]; /* list fields: their items' RT type (sampled) */
    uint32_t item_storage[TINYJIT_REGION_CALLEE_FIELDS];
} RegionCallPlan;

static bool is_region_call(RegOpcode op) { return op == RBC_CALL || op == RBC_CALL_IC; }

static const RegInlineCache* region_site_cache(const RegCode* code, int pc) {
    const uint16_t index = site_cache_index(code, pc);
    return index != REG_IC_NONE && index < (uint32_t)code->inline_caches.length
               ? c11__at(RegInlineCache, &code->inline_caches, index) : NULL;
}

/*
 * Instances of `type` can be built natively from `argc` arguments, as
 * native_construct() would build them now: its __init__ is the Python
 * function `init`, compiled with a construction plan valid for `type`.
 */
static bool region_constructible(py_Type type, FuncDecl* init, unsigned argc) {
    VM* vm = tinypy_current_vm;
    py_TypeInfo* ti = tinypy_typeinfo(type);
    if(ti->magics_version != vm->type_version) tinypy_tpresolvemagics(ti);
    if(ti->cached_init.type != tp_function || argc > TINYJIT_REGION_MAX_ARGS) return false;
    Function* fn = py_touserdata(&ti->cached_init);
    RegCode* rc = fn->decl->regcode;
    if(fn->decl != init || fn->cfunc != NULL || rc == NULL || rc->jit_code == NULL ||
       init->args.length != (int)argc + 1)
        return false;
    TinyJitCode* code = (TinyJitCode*)rc->jit_code;
    JitEaVirtual* plan = code->constructor;
    if(plan == NULL) return false;
    if(plan->type != type) {
        /* As native_construct() revalidates it (its cached shape was another type's). */
        code->constructor_shape = NULL;
        plan->type = type;
    }
    return JitEa__object_valid(plan);
}

/* The shape-slot field LOAD_ATTR at `pc` read when it was cached (at the current type_version). */
static bool is_load_subscr(RegOpcode op) {
    return op == RBC_LOAD_SUBSCR || op == RBC_LOAD_SUBSCR_OP || op == RBC_LOAD_SUBSCR_BRANCH;
}

/* The container type a subscript at `pc` indexes inline in a region: list or
 * tuple with an int key, as the interpreter's profile mostly saw, whose
 * __getitem__ is still the builtin one (checked again by type_version). */
static py_Type region_item_type(const RegCode* code, int pc) {
    const RegProfileSite* site = RegProfile__site(code, pc);
    uint32_t pair = 0;
    if(site == NULL || site->types.first_count == 0 ||
       RegProfile__type_pair_confidence_16(&site->types, &pair) < 0xC000u)
        return 0;
    const py_Type container = (py_Type)(pair & 0xFFFFu), key = (py_Type)(pair >> 16);
    if(key != tp_int || (container != tp_list && container != tp_tuple)) return 0;
    py_ItemRef method = tinypy_tpfindmagic(tinypy_typeinfo(container), __getitem__);
    if(method == NULL || method->type != tp_nativefunc ||
       method->_cfunc != (container == tp_list ? tinypy_list__getitem__ : tinypy_tuple__getitem__))
        return 0;
    return container;
}

/*
 * The key kind a dict probe at `pc` (CONTAINS when `contains`, else a
 * subscript) handles inline: the interpreter's profile mostly saw an exact
 * dict with an int (DICT_KEY_INT) or str key, and the dict method it stands
 * for is still the builtin one (checked again by type_version).
 */
enum { DICT_KEY_NONE = 0, DICT_KEY_INT, DICT_KEY_STR };
static int region_dict_site(const RegCode* code, int pc, bool contains) {
    const RegProfileSite* site = RegProfile__site(code, pc);
    uint32_t pair = 0;
    if(site == NULL || site->types.first_count == 0 ||
       RegProfile__type_pair_confidence_16(&site->types, &pair) < 0xC000u)
        return DICT_KEY_NONE;
    const py_Type container = (py_Type)(pair & 0xFFFFu), key = (py_Type)(pair >> 16);
    if(container != tp_dict || (key != tp_int && key != tp_str)) return DICT_KEY_NONE;
    py_ItemRef method = tinypy_tpfindmagic(tinypy_typeinfo(tp_dict), contains ? __contains__ : __getitem__);
    if(method == NULL || method->type != tp_nativefunc ||
       method->_cfunc != (contains ? tinypy_dict__contains__ : tinypy_dict__getitem__))
        return DICT_KEY_NONE;
    return key == tp_int ? DICT_KEY_INT : DICT_KEY_STR;
}

static bool region_field_site(const RegCode* code, int pc, TinyRegionField* field) {
    const RegInlineCache* cache = region_site_cache(code, pc);
    if(cache == NULL || cache->kind != REG_IC_KIND_ATTR || cache->variant != REG_ATTR_CACHE_SHAPE_SLOT ||
       cache->version0 != tinypy_current_vm->type_version || cache->guard0 == 0 || cache->index0 > UINT16_MAX)
        return false;
    *field = (TinyRegionField){cache->type, (uint16_t)cache->index0, (Shape*)cache->guard0, cache->version0};
    return true;
}

static bool is_load_attr(RegOpcode op) {
    return op == RBC_LOAD_ATTR || op == RBC_LOAD_ATTR_IC || op == RBC_LOAD_ATTR_OP_IC ||
           op == RBC_LOAD_ATTR_BRANCH_IC;
}

/*
 * How the numeric op at `pc` runs natively: 1 in F64 (float feedback), 0 on
 * ints, -1 not at all. types[] receives its operand types. `kind` (the
 * caller's site kinds, or NULL in a callee) settles it as region_numeric() does.
 */
static int region_op_mode(const RegCode* code, const uint8_t* kind, int pc, RegOpcode op, py_Type types[2]) {
    types[0] = types[1] = tp_int;
    if(kind != NULL) {
        if(kind[pc] == TINYJIT_SITE_FLOAT_ISLAND)
            return profile_float_inputs(code, pc, op, types) && numeric_mir_opcode(op, true) != JIT_OP_NOP ? 1 : -1;
        return kind[pc] == TINYJIT_SITE_ISLAND && numeric_mir_opcode(op, false) != JIT_OP_NOP ? 0 : -1;
    }
    if(profile_float_inputs(code, pc, op, types)) return numeric_mir_opcode(op, true) != JIT_OP_NOP ? 1 : -1;
    types[0] = types[1] = tp_int;
    if(!is_island_op(op) || !profile_expects_int(code, pc, op)) return -1;
    return numeric_mir_opcode(op, false) != JIT_OP_NOP ? 0 : -1;
}

static bool is_region_numeric_op(RegOpcode op) {
    return is_island_op(op) || float_binary_lir(op) != JIT_LIR__COUNT;
}

/* The type the first instruction from `pc` on that reads `reg` (in
 * straight-line code) needs it to have as a numeric operand: tp_int,
 * tp_float, or 0 (another use, or none). */
static py_Type region_use_type(const RegCode* code, const uint8_t* kind, int pc, unsigned reg) {
    for(int p = pc; p < code->code.length; p++) {
        const RegBytecode w = c11__getitem(RegBytecode, &code->code, p);
        const RegOpcode op = RBC_OP(w);
        int targets[2];
        if(op == RBC_NOP) continue;
        if(is_region_numeric_op(op) && !is_identity_op(op)) {
            const bool immediate = is_arith_i8(op) || is_compare_i8(op);
            const bool left = RBC_B(w) == reg, right = !immediate && RBC_C(w) == reg;
            if(left || right) {
                py_Type types[2];
                if(region_op_mode(code, kind, p, op, types) < 0) return 0;
                if(left && right && types[0] != types[1]) return 0;
                return left ? types[0] : types[1];
            }
        } else if(op == RBC_MOVE && RBC_B(w) == reg) {
            if(RBC_A(w) == reg) continue;
            return region_use_type(code, kind, p + 1, RBC_A(w));
        } else if((op == RBC_CMP_BRANCH || op == RBC_CMP_I8_BRANCH) &&
                  (RBC_A(w) == reg || (op == RBC_CMP_BRANCH && RBC_B(w) == reg))) {
            /* A compare-branch reads A and B (an immediate for CMP_I8_BRANCH), typed by its profile. */
            py_Type types[2];
            if(!region_compare_types(code, p, types)) return op == RBC_CMP_I8_BRANCH ? tp_int : 0;
            const bool left = RBC_A(w) == reg, right = op == RBC_CMP_BRANCH && RBC_B(w) == reg;
            if(left && right && types[0] != types[1]) return 0;
            return left ? types[0] : types[1];
        } else if(RBC_A(w) == reg || RBC_B(w) == reg || RBC_C(w) == reg || branch_targets(code, p, targets) != 0) {
            return 0;
        }
        if(RBC_A(w) == reg) return 0;
    }
    return 0;
}

/* Whether any branch of `code` targets a PC in (from, to]. */
static bool region_targets_between(const RegCode* code, int from, int to) {
    for(int pc = 0; pc < code->code.length; pc += instruction_width(code, pc)) {
        int targets[2];
        const int count = branch_targets(code, pc, targets);
        for(int i = 0; i < count; i++)
            if(targets[i] > from && targets[i] <= to) return true;
    }
    return false;
}

/* The callee body interpreted on abstract values: rb == NULL checks it and
 * fills the plan's decisions; otherwise builds it into the region (defined
 * with the region builder). */
struct RegionBuild;
static bool region_callee(struct RegionBuild* rb, RegionCallPlan* plan, int pc);

/* The start of the window closing at CALL `call` (A, argc), or -1. */
static int region_call_window(const RegCode* code, const CodeObject* source, const uint8_t* kind,
                              const JitEaResult* ea, int call, unsigned a, unsigned argc) {
    for(int p = call - 1; p >= 0 && p >= call - TINYJIT_REGION_CALL_WINDOW; p--) {
        const RegBytecode w = c11__getitem(RegBytecode, &code->code, p);
        const RegOpcode op = RBC_OP(w);
        if(RBC_A(w) == a) return region_targets_between(code, p, call) ? -1 : p;
        if(op == RBC_SUPER_DATA || RBC_A(w) <= a || RBC_A(w) >= a + 2u + argc) return -1;
        if(kind[p] == TINYJIT_SITE_VIRTUAL || (ea->materialize != NULL && ea->materialize[p])) return -1;
        if(op == RBC_LOAD_NIL || op == RBC_MOVE || op == RBC_LOAD_I16) continue; /* LOAD_NIL: placement checked later */
        if(op == RBC_LOAD_CONST) {
            if(RBC_BX(w) >= source->consts.length) return -1;
            const py_Type type = c11__at(py_TValue, &source->consts, RBC_BX(w))->type;
            if(type != tp_int && type != tp_float) return -1;
            continue;
        }
        if(is_region_global_load(op) && region_global_type(code, source, p) != RT_NONE) continue;
        if(kind[p] == TINYJIT_SITE_ISLAND || kind[p] == TINYJIT_SITE_FLOAT_ISLAND) {
            int targets[2];
            if(branch_targets(code, p, targets) != 0) return -1;
            continue;
        }
        return -1;
    }
    return -1;
}

static void region_plan_params(RegionCallPlan* plan) {
    for(int i = 0; i < TINYJIT_MIR_INLINE_REGS; i++) {
        plan->param_reg[i] = UINT32_MAX;
        plan->param_kind[i] = CV_UNDEF;
        plan->param_type[i] = RT_NONE;
    }
}

/* A Python function `callable` that can be inlined with `nargs` arguments. */
static bool region_inlinable_function(const py_TValue* callable, FuncDecl* decl, int nargs) {
    if(callable == NULL || callable->type != tp_function) return false;
    const Function* fn = py_touserdata((py_Ref)callable);
    return fn->decl == decl && fn->cfunc == NULL && decl->type == FuncType_SIMPLE && !Memo__guards_calls(decl) &&
           !decl->nested && decl->args.length == nargs && nargs <= TINYJIT_MIR_INLINE_REGS;
}

/* The binary operator's magic method name (and whether it is one). */
static py_Name region_dunder_name(RegOpcode op) {
    switch(op) {
        case RBC_ADD: return __add__;
        case RBC_SUB: return __sub__;
        case RBC_MUL: return __mul__;
        case RBC_TRUEDIV: return __truediv__;
        case RBC_FLOORDIV: return __floordiv__;
        case RBC_MOD: return __mod__;
        case RBC_CMP_LT: return __lt__;
        case RBC_CMP_LE: return __le__;
        case RBC_CMP_GT: return __gt__;
        case RBC_CMP_GE: return __ge__;
        case RBC_CMP_EQ: return __eq__;
        case RBC_CMP_NE: return __ne__;
        default: return 0;
    }
}

/* An operator on an instance of a class defining it in Python: inlined. */
static bool region_dunder_plan(const RegCode* code, const uint8_t* kind, const JitEaResult* ea, int pc,
                               RegionCallPlan* plan) {
    const RegBytecode word = c11__getitem(RegBytecode, &code->code, pc);
    const RegOpcode op = RBC_OP(word);
    /* A compare-branch tests the operator's result instead of storing it. */
    const bool branch = op == RBC_CMP_BRANCH;
    const py_Name name = region_dunder_name(branch ? compare_from_code(RBC_C(word)) : op);
    const unsigned a = branch ? UINT32_MAX : RBC_A(word);
    const unsigned b = branch ? RBC_A(word) : RBC_B(word), c = branch ? RBC_B(word) : RBC_C(word);
    if(name == 0 || kind[pc] == TINYJIT_SITE_ISLAND || kind[pc] == TINYJIT_SITE_FLOAT_ISLAND ||
       (!branch && (a >= (unsigned)code->nregs || reg_may_alias_virtual(ea, a))) ||
       (branch && pc + 1 >= code->code.length) ||
       b >= (unsigned)code->nregs || c >= (unsigned)code->nregs || reg_may_alias_virtual(ea, b) ||
       reg_may_alias_virtual(ea, c))
        return false;
    const RegProfileSite* site = RegProfile__site(code, pc);
    uint32_t pair = 0;
    if(site == NULL || site->types.first_count == 0 ||
       RegProfile__type_pair_confidence_16(&site->types, &pair) < 0xC000u)
        return false;
    const py_Type left = (py_Type)(pair & 0xFFFFu);
    if(left == tp_int || left == tp_float || left == tp_bool || !tinypy_typeinfo(left)->is_python) return false;
    py_Name inplace = RegVM__inplace_name(op);
    if(inplace && py_tpfindmagic(left, inplace)) return false;
    py_ItemRef method = tinypy_tpfindmagic(tinypy_typeinfo(left), name);
    if(method == NULL || method->type != tp_function) return false;
    const Function* fn = py_touserdata((py_Ref)method);
    memset(plan, 0, sizeof(*plan));
    region_plan_params(plan);
    plan->kind = CALL_DUNDER;
    plan->decl = fn->decl;
    if(!region_inlinable_function(method, plan->decl, 2)) return false;
    plan->start = plan->call = pc;
    plan->dst = a;
    plan->types[0] = left;
    plan->nparams = 2;
    plan->param_reg[0] = b;
    plan->param_reg[1] = c;
    plan->callee = RegVM__ensure_code(plan->decl);
    if(!region_callee(NULL, plan, pc)) return false;
    /* A branch needs a number to test (an int or a bool). */
    return !branch || (plan->result == CV_NUM && plan->result_type != RT_FLOAT);
}

static bool is_region_dunder_site(RegOpcode op) { return region_dunder_name(op) != 0 || op == RBC_CMP_BRANCH; }

/* The inlining plan of the call at `call` (or the operator there), if it can be a region member. */
static bool region_call_plan(const RegCode* code, const CodeObject* source, const uint8_t* kind,
                             const JitEaResult* ea, int call, RegionCallPlan* plan) {
    const RegBytecode word = c11__getitem(RegBytecode, &code->code, call);
    if(!is_region_call(RBC_OP(word))) return region_dunder_plan(code, kind, ea, call, plan);
    if(RBC_C(word) != 0) return false;
    const unsigned a = RBC_A(word), argc = RBC_B(word);
    if(a + 2u + argc > (unsigned)code->nregs || argc > TINYJIT_MIR_INLINE_REGS - 1) return false;
    for(unsigned r = a; r < a + 2u + argc; r++)
        if(reg_may_alias_virtual(ea, r)) return false;
    const RegInlineCache* cache = region_site_cache(code, call);
    if(cache == NULL || cache->kind != REG_IC_KIND_CALL || cache->guard1 == 0) return false;
    memset(plan, 0, sizeof(*plan));
    region_plan_params(plan);
    plan->call = call;
    plan->dst = a;
    plan->start = region_call_window(code, source, kind, ea, call, a, argc);
    if(plan->start < 0) return false;
    const RegBytecode load = c11__getitem(RegBytecode, &code->code, plan->start);
    const RegOpcode op = RBC_OP(load);
    /* LOAD_NIL only right after a global function or class load. */
    const bool method = op == RBC_LOAD_METHOD_IC || op == RBC_LOAD_METHOD;
    for(int p = plan->start + 1; p < call; p++) {
        const RegBytecode w = c11__getitem(RegBytecode, &code->code, p);
        if(RBC_OP(w) == RBC_LOAD_NIL && (method || p != plan->start + 1 || RBC_A(w) != a + 1u)) return false;
    }
    if(!method) {
        if(!is_region_global_load(op) || plan->start + 1 >= call) return false;
        const RegBytecode nil = c11__getitem(RegBytecode, &code->code, plan->start + 1);
        if(RBC_OP(nil) != RBC_LOAD_NIL || RBC_A(nil) != a + 1u) return false;
    }
    if(cache->variant == REG_CALL_CACHE_CONSTRUCT) {
        /* A global class: its instance built from the arguments (no callee code). */
        const py_TValue* callable = NULL;
        if(method || cache->argc != argc || cache->version0 != tinypy_current_vm->type_version ||
           region_global_dict(code, source, plan->start, &callable) == NULL || callable->type != tp_type ||
           py_totype((py_Ref)callable) != cache->type)
            return false;
        plan->kind = CALL_CONSTRUCT;
        plan->klass = cache->type;
        plan->init = plan->decl = (FuncDecl*)cache->guard1;
        return region_constructible(plan->klass, plan->init, argc);
    }
    if(cache->variant != REG_CALL_CACHE_PY_SIMPLE || cache->argc != argc) return false;
    plan->decl = (FuncDecl*)cache->guard1;
    const py_TValue* callable = NULL;
    if(method) {
        const RegInlineCache* bound = region_site_cache(code, plan->start);
        if(bound == NULL || bound->kind != REG_IC_KIND_METHOD || bound->variant != REG_METHOD_CACHE_BIND_SELF ||
           bound->version0 != tinypy_current_vm->type_version || bound->slot == NULL)
            return false;
        callable = bound->slot;
        plan->kind = CALL_METHOD;
        /* self: the receiver, still in R[A] for the interpreter. */
        plan->param_reg[0] = a;
        for(unsigned i = 0; i < argc; i++) plan->param_reg[1 + i] = a + 2u + i;
        plan->nparams = (int)argc + 1;
    } else {
        if(region_global_dict(code, source, plan->start, &callable) == NULL) return false;
        plan->kind = CALL_FUNCTION;
        for(unsigned i = 0; i < argc; i++) plan->param_reg[i] = a + 2u + i;
        plan->nparams = (int)argc;
    }
    if(!region_inlinable_function(callable, plan->decl, plan->nparams)) return false;
    plan->callee = RegVM__ensure_code(plan->decl);
    plan->caller = code;
    plan->caller_source = source;
    return region_callee(NULL, plan, call);
}

/* The inlinable call whose window starts at `start`. */
static bool region_call_from_start(const RegCode* code, const CodeObject* source, const uint8_t* kind,
                                   const JitEaResult* ea, int start, RegionCallPlan* plan) {
    const unsigned a = RBC_A(c11__getitem(RegBytecode, &code->code, start));
    for(int p = start + 1; p < code->code.length && p <= start + TINYJIT_REGION_CALL_WINDOW; p++) {
        const RegBytecode w = c11__getitem(RegBytecode, &code->code, p);
        if(is_region_call(RBC_OP(w)) && RBC_A(w) == a)
            return region_call_plan(code, source, kind, ea, p, plan) && plan->start == start;
        if(RBC_A(w) <= a) return false;
    }
    return false;
}

/* `header`: pc is the region's first PC or an inner loop header (FOR only there). */
/* Whether `reg` at `pc` was last written, in straight-line code before it, by
 * a BUILD_LIST (list) or a LOAD_I16 (!list: a constant index). */
/* Where the container a subscript at `pc` names in `reg` comes from: a
 * local register, read directly or through an attribute (`name`, else -1),
 * moved into temporaries in straight-line code. */
static bool subscript_origin(const RegCode* code, int pc, unsigned reg, unsigned* local, int* name) {
    *name = -1;
    for(int p = pc - 1; reg >= (unsigned)code->temp_base; p--) {
        if(p < 0 || pc - p > 12 || region_targets_between(code, p, pc)) return false;
        const RegBytecode w = c11__getitem(RegBytecode, &code->code, p);
        const RegOpcode op = RBC_OP(w);
        if(op == RBC_SUPER_DATA || RBC_A(w) != reg) continue;
        if(op == RBC_MOVE) {
            reg = RBC_B(w);
        } else if(is_load_attr(op) && *name < 0) {
            *name = (int)RBC_B(w); /* in place: the object was in `reg` before */
        } else {
            return false;
        }
    }
    *local = reg;
    return true;
}

/* The frame of the loop being compiled (a loop request runs on it), while
 * compile_function() runs; NULL for other compilations. */
static _Thread_local const py_Frame* tinyjit_compile_frame;

/* Is the container of STORE_SUBSCR `pc` a list? The interpreter does not
 * profile stores. Either one of the function's profiled list reads
 * (LOAD_SUBSCR) indexes the same container (the same local, or the same
 * attribute of it), or the container that local (or its attribute) holds now
 * in the frame running the hot loop is one. A guess: ITEM_ADDR checks it. */
static bool region_store_list_site(const RegCode* code, const CodeObject* source, int pc) {
    const RegBytecode word = c11__getitem(RegBytecode, &code->code, pc);
    unsigned local, other;
    int name, other_name;
    if(!subscript_origin(code, pc, RBC_B(word), &local, &name)) return false;
    for(int p = 0; p < code->code.length; p++) {
        const RegBytecode w = c11__getitem(RegBytecode, &code->code, p);
        if(!is_load_subscr(RBC_OP(w)) || region_item_type(code, p) != tp_list) continue;
        if(subscript_origin(code, p, RBC_B(w), &other, &other_name) && other == local && other_name == name) return true;
    }
    const py_Frame* frame = tinyjit_compile_frame;
    if(frame == NULL || source == NULL || frame->co != source || frame->is_locals_special || frame->locals == NULL ||
       local >= (unsigned)code->nregs)
        return false;
    py_TValue* value = &frame->locals[local];
    if(name >= 0) {
        /* An attribute stored in the instance itself (no descriptor runs). */
        if(name >= source->names.length || !value->is_ptr || value->_obj->slots != TINYPY_OBJ_SHAPED_SLOTS) return false;
        value = py_getdict(value, c11__getitem(py_Name, &source->names, name));
        if(value == NULL) return false;
    }
    return value->type == tp_list;
}

/* The instance types TRUTH also decides (always true; see ir.h). */
typedef struct TinyTruthPlan {
    py_Type always[4];
    int always_count;
} TinyTruthPlan;

/* Adds a sampled value's type to `plan`; false when deciding its truth
 * would run Python code (a __bool__ or __len__ of its class) or too many. */
static bool truth_plan_add(TinyTruthPlan* plan, py_Type type) {
    switch(type) {
        case tp_bool: case tp_int: case tp_float: case tp_NoneType:
        case tp_list: case tp_tuple: case tp_dict: case tp_str:
            return true; /* TRUTH always decides these */
        default: break;
    }
    if(type <= 0 || py_tpfindmagic(type, __bool__) != NULL || py_tpfindmagic(type, __len__) != NULL) return false;
    for(int i = 0; i < plan->always_count; i++)
        if(plan->always[i] == type) return true;
    if(plan->always_count == 4) return false;
    plan->always[plan->always_count++] = type;
    return true;
}

/* The value a local holds in the compiled loop's frame, read directly or
 * through an attribute stored in the instance (no descriptor runs). */
static py_TValue* frame_origin_value(const CodeObject* source, unsigned local, int name) {
    const py_Frame* frame = tinyjit_compile_frame;
    if(frame == NULL || source == NULL || frame->co != source || frame->is_locals_special || frame->locals == NULL)
        return NULL;
    py_TValue* value = &frame->locals[local];
    if(name < 0) return value;
    if(name >= source->names.length || !value->is_ptr || value->_obj->slots != TINYPY_OBJ_SHAPED_SLOTS) return NULL;
    return py_getdict(value, c11__getitem(py_Name, &source->names, name));
}

static uint32_t
    region_list_storage(const RegCode* code, const CodeObject* source, int pc, unsigned reg) {
    unsigned local;
    int name;
    if(!subscript_origin(code, pc, reg, &local, &name)) return 0;
    py_TValue* value = frame_origin_value(source, local, name);
    return value != NULL && value->type == tp_list ? list_storage_flags(value) : 0;
}

/*
 * The types a JUMP_IF* at `pc` may find in `reg` (a value in memory), from
 * the frame running the hot loop: the local itself, its attribute, or the
 * items of the list or tuple it indexes (a sample). False without such
 * evidence, or when one of them needs Python code to be tested.
 */
static bool region_truth_plan(const RegCode* code, const CodeObject* source, int pc, unsigned reg, TinyTruthPlan* plan) {
    memset(plan, 0, sizeof(*plan));
    if(tinyjit_compile_frame == NULL || reg >= (unsigned)code->nregs) return false;
    int name = -1;
    for(int p = pc - 1; reg >= (unsigned)code->temp_base; p--) {
        if(p < 0 || pc - p > 12 || region_targets_between(code, p, pc)) return false;
        const RegBytecode w = c11__getitem(RegBytecode, &code->code, p);
        const RegOpcode op = RBC_OP(w);
        if(op == RBC_SUPER_DATA || RBC_A(w) != reg) continue;
        if(op == RBC_MOVE) {
            reg = RBC_B(w);
        } else if(is_load_attr(op) && name < 0) {
            name = (int)RBC_B(w);
        } else if(is_load_subscr(op) && name < 0) {
            /* An item: sample the container's. */
            unsigned local;
            int container_name;
            if(!subscript_origin(code, p, RBC_B(w), &local, &container_name)) return false;
            py_TValue* container = frame_origin_value(source, local, container_name);
            if(container == NULL || (container->type != tp_list && container->type != tp_tuple)) return false;
            const int n = container->type == tp_list ? py_list_len(container) : py_tuple_len(container);
            if(n <= 0) return false;
            const int stride = n > 64 ? n / 64 : 1;
            for(int i = 0; i < n; i += stride) {
                py_TValue item;
                if(container->type == tp_list)
                    tinypy_list_read(container, i, &item);
                else
                    item = *py_tuple_getitem(container, i);
                if(!truth_plan_add(plan, item.type)) return false;
            }
            return true;
        } else {
            return false;
        }
    }
    py_TValue* value = frame_origin_value(source, reg, name);
    return value != NULL && truth_plan_add(plan, value->type);
}

static bool region_seq_defined(const RegCode* code, int pc, unsigned reg, bool list) {
    for(int p = pc - 1; p >= 0 && p >= pc - TINYJIT_REGION_CALL_WINDOW; p--) {
        const RegBytecode w = c11__getitem(RegBytecode, &code->code, p);
        const RegOpcode op = RBC_OP(w);
        int targets[2];
        if(op == RBC_SUPER_DATA || branch_targets(code, p, targets) != 0 || !falls_through(op)) return false;
        if(region_targets_between(code, p, pc - 1)) return false; /* something jumps in between */
        if(RBC_A(w) != reg) continue;
        if(list) return op == RBC_BUILD_LIST;
        return op == RBC_LOAD_I16;
    }
    return false;
}

static bool region_capable(const RegCode* code, const CodeObject* source, const uint8_t* kind,
                           const JitEaResult* ea, bool header, int pc) {
    if(kind[pc] == TINYJIT_SITE_VIRTUAL || (ea->materialize != NULL && ea->materialize[pc])) return false;
    const RegBytecode word = c11__getitem(RegBytecode, &code->code, pc);
    const RegOpcode op = RBC_OP(word);
    if(kind[pc] == TINYJIT_SITE_ISLAND || kind[pc] == TINYJIT_SITE_FLOAT_ISLAND) return true;
    RegionCallPlan plan;
    if(is_region_global(op)) {
        /* Module globals in place (see JIT_OP_GLOBAL_SLOT): numeric loads and
         * any store. Other values are copied through memory, which only pays
         * for an inlined call (its function, or the receiver of its method);
         * elsewhere an island's cache does the same without a slot per entry. */
        if(RBC_A(word) >= (unsigned)code->nregs || reg_may_alias_virtual(ea, RBC_A(word))) return false;
        if(op == RBC_STORE_GLOBAL) return region_global_dict(code, source, pc, NULL) != NULL;
        if(region_global_type(code, source, pc) != RT_NONE) return true;
        const py_TValue* value = NULL;
        if(region_global_dict(code, source, pc, &value) == NULL) return false;
        /* An instance of a Python class: inlined operators and fields use it (a
         * virtual object carried in the global stays virtual). */
        if(value->type > tp_bool && !py_isnil(value) && tinypy_typeinfo(value->type)->is_python) return true;
        if(region_call_from_start(code, source, kind, ea, pc, &plan)) return true;
        /* A list or tuple the next use indexes inline (a copy the region never writes). */
        if(value->type == tp_list || value->type == tp_tuple) {
            for(int p = pc + 1; p < code->code.length; p++) {
                const RegBytecode w = c11__getitem(RegBytecode, &code->code, p);
                int targets[2];
                if(is_load_subscr(RBC_OP(w)) && RBC_B(w) == RBC_A(word)) return region_item_type(code, p) != 0;
                if(RBC_A(w) == RBC_A(word) || RBC_B(w) == RBC_A(word) || RBC_C(w) == RBC_A(word) ||
                   branch_targets(code, p, targets) != 0)
                    break;
            }
        }
        if(pc + 1 >= code->code.length) return false;
        const RegBytecode next = c11__getitem(RegBytecode, &code->code, pc + 1);
        return (RBC_OP(next) == RBC_LOAD_METHOD || RBC_OP(next) == RBC_LOAD_METHOD_IC) &&
               RBC_A(next) == RBC_A(word) && region_call_from_start(code, source, kind, ea, pc + 1, &plan);
    }
    if(is_region_dunder_site(op) && region_dunder_plan(code, kind, ea, pc, &plan)) return true;
    if(is_load_attr(op)) {
        /* A field of an instance in a register: a number typed for its
         * consumer, or any value copied into the register (region_copy_field). */
        TinyRegionField field;
        const unsigned a = RBC_A(word);
        return a < (unsigned)code->nregs && !reg_may_alias_virtual(ea, a) && region_field_site(code, pc, &field);
    }
    if(op == RBC_BUILD_LIST || op == RBC_BUILD_TUPLE) {
        /* A list or tuple of numbers the region keeps virtual (region_build_seq). */
        const unsigned a = RBC_A(word), b = RBC_B(word), n = RBC_C(word), nregs = (unsigned)code->nregs;
        return n >= 1 && n <= TINYJIT_VIRTUAL_FIELDS && a < nregs && b + n <= nregs && !reg_may_alias_virtual(ea, a);
    }
    if(op == RBC_STORE_SUBSCR) {
        /* An item of a list built just before (straight-line), at a constant
         * index; or of a real list at an int index (region_list_store). */
        const unsigned a = RBC_A(word), b = RBC_B(word), c = RBC_C(word), nregs = (unsigned)code->nregs;
        if(region_seq_defined(code, pc, b, true) && region_seq_defined(code, pc, c, false)) return true;
        return a < nregs && b < nregs && c < nregs && !reg_may_alias_virtual(ea, b) &&
               region_store_list_site(code, source, pc);
    }
    if(is_load_subscr(op)) {
        /* list/tuple[int] (see JIT_OP_ITEM_ADDR). */
        const unsigned a = RBC_A(word), b = RBC_B(word), c = RBC_C(word), nregs = (unsigned)code->nregs;
        return a < nregs && b < nregs && c < nregs && !reg_may_alias_virtual(ea, a) &&
               !reg_may_alias_virtual(ea, b) &&
               (region_item_type(code, pc) != 0 || region_dict_site(code, pc, false) != DICT_KEY_NONE);
    }
    if(op == RBC_CONTAINS || op == RBC_NOT_CONTAINS) {
        /* key in dict (see JIT_OP_DICT_FIND). */
        const unsigned a = RBC_A(word), b = RBC_B(word), c = RBC_C(word), nregs = (unsigned)code->nregs;
        return a < nregs && b < nregs && c < nregs && !reg_may_alias_virtual(ea, a) &&
               region_dict_site(code, pc, true) != DICT_KEY_NONE;
    }
    switch(op) {
        case RBC_CALL: case RBC_CALL_IC:
            return region_call_plan(code, source, kind, ea, pc, &plan);
        case RBC_LOAD_METHOD: case RBC_LOAD_METHOD_IC:
            return region_call_from_start(code, source, kind, ea, pc, &plan);
        case RBC_LOAD_NIL:
            return pc > 0 && is_region_global_load(RBC_OP(c11__getitem(RegBytecode, &code->code, pc - 1))) &&
                   region_call_from_start(code, source, kind, ea, pc - 1, &plan) && plan.kind != CALL_METHOD;
        default: break;
    }
    switch(op) {
        case RBC_NOP: case RBC_LOAD_I16: case RBC_JUMP:
        case RBC_JUMP_IF_TRUE: case RBC_JUMP_IF_FALSE:
        case RBC_JUMP_IF_TRUE_OR_POP: case RBC_JUMP_IF_FALSE_OR_POP:
            return true;
        case RBC_LOAD_BOOL:
            /* True or False; other forms are the lowering's guards. */
            return RBC_B(word) <= 1u && RBC_C(word) == 0u && RBC_A(word) < (unsigned)code->nregs;
        case RBC_LOAD_CONST: {
            if(RBC_BX(word) >= source->consts.length) return false;
            const py_Type type = c11__at(py_TValue, &source->consts, RBC_BX(word))->type;
            return type == tp_int || type == tp_float;
        }
        case RBC_MOVE:
            return !reg_may_alias_virtual(ea, RBC_A(word)) && !reg_may_alias_virtual(ea, RBC_B(word));
        case RBC_NEG:
            return RBC_A(word) < (unsigned)code->nregs && RBC_B(word) < (unsigned)code->nregs &&
                   region_neg_type(code, pc) != 0;
        case RBC_CMP_BRANCH: case RBC_CMP_I8_BRANCH: {
            py_Type types[2];
            return pc + 1 < code->code.length && region_compare_types(code, pc, types);
        }
        case RBC_FOR_ITER: case RBC_FOR_RANGE: case RBC_FOR_LIST: case RBC_FOR_TUPLE:
            return header && RBC_A(word) + 1u < (unsigned)code->nregs &&
                   !reg_may_alias_virtual(ea, RBC_A(word) + 1u);
        case RBC_FOR_UNPACK:
            /* Only heading a loop iterated in registers over a list (region_range_fits). */
            return header && RBC_A(word) + 1u < (unsigned)code->nregs &&
                   !reg_may_alias_virtual(ea, RBC_A(word) + 1u) &&
                   region_list_iterator(code, source, pc, RBC_A(word), NULL);
        case RBC_FOR_DICT: case RBC_FOR_DICT_UNPACK:
            /* Dict steps only in registers (region_range_fits), keys/values or fused items. */
            return header && RBC_A(word) + 1u < (unsigned)code->nregs && !reg_may_alias_virtual(ea, RBC_A(word) + 1u) &&
                   (RBC_OP(word) == RBC_FOR_DICT || region_dict_items_unpack(code, pc));
        case RBC_UNPACK_SEQUENCE: {
            if(pc > 0 && region_dict_items_unpack(code, pc - 1) && !reg_may_alias_virtual(ea, RBC_A(word)) &&
               !reg_may_alias_virtual(ea, RBC_A(word) + 1u))
                return true;
            uint32_t imm;
            if(!region_unpack_site(code, source, pc, &imm) || reg_may_alias_virtual(ea, RBC_B(word))) return false;
            for(unsigned i = 0; i < RBC_C(word); i++)
                if(reg_may_alias_virtual(ea, RBC_A(word) + i)) return false;
            return true;
        }
        default: return false;
    }
}

/*
 * A list/tuple build a native region keeps virtual itself: inside a loop
 * (the innermost [header, backedge] around it) whose every instruction a
 * region can run, so the region needs no hole for its uses. Escape analysis
 * then leaves it alone.
 */
static bool region_owns_build(const RegCode* code, const CodeObject* source, const uint8_t* kind,
                              const JitEaResult* ea, int pc) {
    if(!region_capable(code, source, kind, ea, false, pc)) return false;
    int header = -1, backedge = -1;
    for(int q = pc; q < code->code.length; q += instruction_width(code, q)) {
        int targets[2];
        const int count = branch_targets(code, q, targets);
        for(int i = 0; i < count; i++)
            if(targets[i] <= pc && targets[i] > header) {
                header = targets[i];
                backedge = q;
            }
    }
    if(header < 0) return false;
    for(int p = header; p <= backedge; p += instruction_width(code, p))
        if(!region_capable(code, source, kind, ea, p == header, p)) return false;
    return true;
}

/*
 * Shrink [first, last) until every member is reached from inside only
 * through region edges or side entries; every interior backward edge to a
 * member either targets `first` or closes an inner loop whose whole span
 * [header, source] is members (no holes inside inner loops); every profiled
 * loop header inside is such an inner header; and a compare-branch keeps its
 * payload word. Trailing holes are dropped.
 */
static int region_constrain(const RegCode* code, int first, int last, const bool* member) {
    bool changed = true;
    while(changed && last > first) {
        changed = false;
        bool inner[TINYJIT_REGION_MAX_CODE] = {false};
        for(int pc = 0; pc < code->code.length && !changed; pc += instruction_width(code, pc)) {
            int targets[2];
            const int count = branch_targets(code, pc, targets);
            const bool src_member = pc >= first && pc < last && member[pc - first];
            for(int i = 0; i < count; i++) {
                const int t = targets[i];
                if(t <= first || t >= last || t > pc || !member[t - first]) continue;
                bool whole = src_member;
                for(int p = t; p <= pc && whole; p++) whole = member[p - first];
                if(whole) {
                    inner[t - first] = true;
                } else {
                    last = t;
                    changed = true;
                    break;
                }
            }
        }
        if(changed) continue;
        c11__foreach(RegLoopProfile, &code->loop_profiles, loop) {
            if(loop->header_pc > first && loop->header_pc < last && member[loop->header_pc - first] &&
               !inner[loop->header_pc - first]) {
                last = loop->header_pc;
                changed = true;
            }
        }
        while(last > first && !member[last - 1 - first]) {
            last--;
            changed = true;
        }
        if(last > first) {
            const RegOpcode op = RBC_OP(c11__getitem(RegBytecode, &code->code, last - 1));
            /* Never separate a compare-branch from its payload word. */
            if(op == RBC_CMP_BRANCH || op == RBC_CMP_I8_BRANCH) {
                last--;
                changed = true;
            }
        }
    }
    return last;
}

/* The candidate region starting at `first`; *useful when it has control flow and numeric work
 * (module globals included). */
static int region_form(const RegCode* code, const CodeObject* source, const uint8_t* kind,
                       const JitEaResult* ea, const uint8_t* loop_targets, int first, bool holes,
                       bool* member, bool* useful) {
    int pc = first, last = first, gap = 0;
    memset(member, 0, sizeof(bool) * TINYJIT_REGION_MAX_CODE);
    *useful = false;
    if(!region_capable(code, source, kind, ea, true, first)) return first;
    while(pc < code->code.length) {
        const int width = instruction_width(code, pc);
        if(pc + width - first > TINYJIT_REGION_MAX_CODE) break;
        const bool header = pc == first || loop_targets[pc];
        const RegOpcode op = RBC_OP(c11__getitem(RegBytecode, &code->code, pc));
        const bool capable = region_capable(code, source, kind, ea, header, pc);
        /* Inner loops of a loop region are members as a whole (region_constrain);
         * one whose header cannot be a member ends the region. Other regions
         * stop before loops, which then form loop regions of their own. */
        if(pc > first && loop_targets[pc] && (!capable || !loop_targets[first])) break;
        if(capable) {
            for(int i = 0; i < width; i++) member[pc + i - first] = true;
            last = pc + width;
            gap = 0;
        } else if(!holes || ++gap > TINYJIT_REGION_MAX_GAP || is_region_for(op) || op == RBC_FOR_DICT ||
                  op == RBC_FOR_DICT_UNPACK || op == RBC_FOR_UNPACK ||
                  op == RBC_FOR_STR || op == RBC_FOR_GENERATOR || op == RBC_FOR_ARRAY2D) {
            break;
        }
        pc += width;
    }
    /* Members between two holes that do no numeric work and transfer no
     * control (argument moves around a call) only add region transitions. */
    for(int p = first; p < last;) {
        if(!member[p - first]) {
            p += instruction_width(code, p);
            continue;
        }
        int end = p;
        bool work = false;
        while(end < last && member[end - first]) {
            int targets[2];
            const RegOpcode op = RBC_OP(c11__getitem(RegBytecode, &code->code, end));
            work |= kind[end] == TINYJIT_SITE_ISLAND || kind[end] == TINYJIT_SITE_FLOAT_ISLAND || is_region_call(op) ||
                    is_load_attr(op) || is_load_subscr(op) || op == RBC_STORE_SUBSCR || region_dunder_name(op) != 0 ||
                    branch_targets(code, end, targets) != 0;
            end += instruction_width(code, end);
        }
        const bool inner = p > first && end < last; /* holes on both sides */
        if(inner && !work) memset(member + (p - first), 0, sizeof(bool) * (size_t)(end - p));
        p = end;
    }
    last = region_constrain(code, first, last, member);
    bool control = false, numeric = false;
    for(int p = first; p < last; p += instruction_width(code, p)) {
        if(!member[p - first]) continue;
        int targets[2];
        control |= branch_targets(code, p, targets) != 0;
        /* Globals read or written in place count as work: islands reach them through caches. */
        const RegOpcode op = RBC_OP(c11__getitem(RegBytecode, &code->code, p));
        /* So do list and dict items read or written in place (ITEM_ADDR, DICT_FIND). */
        numeric |= kind[p] == TINYJIT_SITE_ISLAND || kind[p] == TINYJIT_SITE_FLOAT_ISLAND ||
                   is_region_global(op) || is_region_call(op) || is_load_attr(op) || is_load_subscr(op) ||
                   op == RBC_STORE_SUBSCR || region_dunder_name(op) != 0;
    }
    *useful = control && numeric;
    return last;
}

static int region_block_of(const RegionBuild* rb, int pc) {
    if(pc < rb->first || pc >= rb->last) return -1;
    return rb->block_at[pc - rb->first];
}

static JitValueId region_value(const RegionReg* r) {
    if(r->type == RT_RAW || r->type == RT_COPY) return JIT_INVALID_VALUE;
    return r->type == RT_FLOAT ? r->fval : r->ival;
}

/* State index `reg` as an operand of ops that read a value in memory:
 * a register, or 0x100 | k for global slot k. */
static uint32_t region_operand_reg(const RegionBuild* rb, unsigned reg) {
    const unsigned nregs = (unsigned)rb->code->nregs;
    return reg < nregs ? reg : 0x100u | (reg - nregs);
}

/* The register whose memory holds `reg`'s value: its source while `reg` is a
 * pending copy, else itself. */
static unsigned region_source(const RegionBuild* rb, unsigned reg) {
    const RegionReg* r = &rb->st[reg];
    return r->type == RT_COPY && r->pending ? (unsigned)r->ival : reg;
}

/* State index `reg` is part of the range loop's state (range_base + RANGE_*). */
static bool region_is_range(const RegionBuild* rb, unsigned reg) {
    return rb->range_reg >= 0 && reg >= rb->range_base;
}

/* State index `reg` is a module global's pseudo-register (slot reg - nregs). */
static bool region_is_flag(const RegionBuild* rb, unsigned reg) { return rb->flag_slot >= 0 && (int)reg == rb->flag_slot; }

static bool region_is_global(const RegionBuild* rb, unsigned reg) {
    return reg >= (unsigned)rb->code->nregs && !region_is_range(rb, reg) && !region_is_flag(rb, reg);
}

/* Values that outlive a block: locals, globals and the range state (temporaries die at joins). */
static bool region_survives(const RegionBuild* rb, unsigned reg) {
    return reg < (unsigned)rb->code->temp_base || reg >= (unsigned)rb->code->nregs;
}

static bool region_alias(const RegionBuild* rb, unsigned reg) {
    return reg < (unsigned)rb->code->nregs && reg_may_alias_virtual(rb->ea, reg);
}

/* STORE_SLOT of one value word (kind as in emit_value_write()). */
static void region_store_slot(RegionBuild* rb, unsigned k, JitValueId value, unsigned kind) {
    JitImmediate imm = {.u32 = kind};
    jit_builder_emit(rb->builder, JIT_OP_STORE_SLOT, jit_type_unknown(JIT_TYPE_VOID), &value, 1, imm, k);
}

static void region_copy_state(RegionBuild* rb, unsigned dst, unsigned src);

static void region_store(RegionBuild* rb, unsigned reg, const RegionReg* st) {
    const RegionReg* r = &st[reg];
    if(region_is_flag(rb, reg)) return; /* never in the frame */
    if(r->carried && rb->lazy[reg] && r->type == RT_INT && r->ival != JIT_INVALID_VALUE && rb->flag_slot >= 0 &&
       st[rb->flag_slot].ival != JIT_INVALID_VALUE) {
        /* Real only once the loop has iterated (the flag of this state): written under it. */
        const JitValueId operands[2] = {r->ival, st[rb->flag_slot].ival};
        JitImmediate flags = {.u32 = 0u | TINYJIT_STORE_IF_FLAG};
        jit_builder_emit(rb->builder, JIT_OP_STORE_REG, jit_type_unknown(JIT_TYPE_VOID), operands, 2, flags, reg);
        return;
    }
    if(r->type == RT_COPY) {
        region_copy_state(rb, reg, (unsigned)r->ival);
        return;
    }
    if(region_is_range(rb, reg)) {
        /* Only the current is ever written: it goes back into the iterator. */
        if(reg - rb->range_base != RANGE_CUR || r->type != RT_INT) return;
        const JitValueId value = r->ival;
        JitImmediate kind = {.u32 = rb->range_kind};
        jit_builder_emit(rb->builder, JIT_OP_RANGE_STORE, jit_type_unknown(JIT_TYPE_VOID), &value, 1, kind,
                         (uint32_t)rb->range_reg);
        return;
    }
    if(region_is_global(rb, reg)) {
        const unsigned k = reg - (unsigned)rb->code->nregs;
        if(r->type == RT_RAW) {
            region_store_slot(rb, k, r->ival, 4u);
            region_store_slot(rb, k, r->fval, r->raw == RT_FLOAT ? 6u : 5u);
        } else {
            region_store_slot(rb, k, region_value(r), r->type == RT_FLOAT ? 2u : r->type == RT_BOOL ? 1u : 0u);
        }
        return;
    }
    if(r->type == RT_RAW) {
        mir_store_register(rb->builder, r->ival, reg, 4u, 0);
        mir_store_register(rb->builder, r->fval, reg, r->raw == RT_FLOAT ? 6u : 5u, 0);
        return;
    }
    mir_store_register(rb->builder, region_value(r), reg,
                       r->type == RT_FLOAT ? 2u : r->type == RT_BOOL ? 1u : 0u, 0);
}

/* Copy the value of state index `src` (in memory) into state index `dst`. */
static void region_copy_state(RegionBuild* rb, unsigned dst, unsigned src) {
    const unsigned nregs = (unsigned)rb->code->nregs;
    if(dst == src) return;
    if(!region_is_global(rb, dst) && !region_is_global(rb, src)) {
        mir_store_register(rb->builder, rb->dummy, dst, 3u, src);
    } else if(region_is_global(rb, dst) && !region_is_global(rb, src)) {
        JitImmediate kind = {.u32 = 3u | (src << 8)};
        jit_builder_emit(rb->builder, JIT_OP_STORE_SLOT, jit_type_unknown(JIT_TYPE_VOID), NULL, 0, kind, dst - nregs);
    } else if(!region_is_global(rb, dst)) {
        JitImmediate copy = {.u32 = TINYJIT_COPY_SLOT};
        const JitInstId inst = jit_builder_emit(rb->builder, JIT_OP_LOAD_SLOT, jit_type_unknown(JIT_TYPE_VOID), NULL, 0,
                                                copy, (src - nregs) | (dst << 8));
        jit_region_inst(rb->region, inst)->effects |= JIT_EFFECT_WRITE_RUNTIME | JIT_EFFECT_BARRIER;
    } else {
        JitImmediate kind = {.u32 = 7u | ((src - nregs) << 8)};
        jit_builder_emit(rb->builder, JIT_OP_STORE_SLOT, jit_type_unknown(JIT_TYPE_VOID), NULL, 0, kind, dst - nregs);
    }
}

/* Build virtual record `rec` into state index `target` (MATERIALIZE); a
 * carried one only when fresh (else `target`, its home, still holds it). */
static void region_build_virtual(RegionBuild* rb, int rec, unsigned target) {
    const RegionVirtual* v = &rb->vrec[rec];
    const TinyVirtualPlan* plan = &rb->data.vplans[v->plan];
    const unsigned nregs = (unsigned)rb->code->nregs;
    JitValueId operands[TINYJIT_VIRTUAL_FIELDS + 1];
    uint32_t count = 0;
    for(int i = 0; i < plan->nfields; i++) operands[count++] = v->field[i];
    const bool conditional = v->fresh != JIT_INVALID_VALUE;
    if(conditional) operands[count++] = v->fresh;
    JitImmediate imm = {.u32 = v->plan};
    jit_builder_emit(rb->builder, JIT_OP_MATERIALIZE, jit_type_unknown(JIT_TYPE_VOID), operands, count, imm,
                     (region_is_global(rb, target) ? 0x100u | (target - nregs) : target) | (conditional ? 0x200u : 0u));
    rb->data.allocates = true;
    rb->virtuals_built++;
}

/*
 * Write the pending states selected by `mask` (all of them when NULL) of `st`
 * to memory. A virtual object is built once, into its first target (a
 * carried one into its home), and every other pending state naming it
 * (selected or not: one object, every alias) gets a copy; they all stop being
 * pending.
 */
static void region_store_set(RegionBuild* rb, RegionReg* st, const bool* mask) {
    for(unsigned reg = 0; reg < rb->nstate; reg++) {
        if(!st[reg].pending || st[reg].type == RT_VOBJ || (mask != NULL && !mask[reg])) continue;
        region_store(rb, reg, st);
        st[reg].pending = false;
        if(st[reg].type == RT_COPY) st[reg].type = RT_NONE; /* a value in memory, type unknown */
    }
    for(unsigned reg = 0; reg < rb->nstate; reg++) {
        if(!st[reg].pending || st[reg].type != RT_VOBJ || (mask != NULL && !mask[reg])) continue;
        const int rec = (int)st[reg].ival;
        const RegionVirtual* v = &rb->vrec[rec];
        unsigned target = reg;
        if(v->fresh != JIT_INVALID_VALUE) {
            /* Its home must still name it (region_retire): there it is either
             * the original object or, fresh, built now. */
            if(v->home < 0 || st[v->home].type != RT_VOBJ || (int)st[v->home].ival != rec || !st[v->home].pending) {
                rb->overflow = true;
                return;
            }
            target = (unsigned)v->home;
        }
        region_build_virtual(rb, rec, target);
        st[target].pending = false;
        for(unsigned other = 0; other < rb->nstate; other++) {
            if(other == target || !st[other].pending || st[other].type != RT_VOBJ || (int)st[other].ival != rec) continue;
            region_copy_state(rb, other, target);
            st[other].pending = false;
        }
    }
}

/* `reg` is about to stop naming what it names: a carried virtual object it is
 * the home of is settled first while other states still name it (their copy
 * needs the home's memory). */
static void region_retire(RegionBuild* rb, unsigned reg);
static bool region_entry_item(RegionBuild* rb, unsigned reg, py_Type type);
static JitBlockId region_new_block(RegionBuild* rb, int src, uint32_t frequency);
static uint32_t region_frequency(const RegionBuild* rb, int b);
static void region_flush(RegionBuild* rb, unsigned reg) {
    if(!rb->st[reg].pending) return;
    if(rb->st[reg].type == RT_VOBJ) {
        bool mask[TINYJIT_REGION_STATE] = {false};
        mask[reg] = true;
        region_store_set(rb, rb->st, mask);
        return;
    }
    region_store(rb, reg, rb->st);
    rb->st[reg].pending = false;
    if(rb->st[reg].type == RT_COPY) rb->st[reg].type = RT_NONE;
}

/* `reg` is about to change (its memory or its state): copies of it that are
 * still pending are written first, from the value it holds now. */
static void region_unshare(RegionBuild* rb, unsigned reg) {
    if(rb->dict_cache.valid && (rb->dict_cache.container == reg || rb->dict_cache.key_reg == reg))
        rb->dict_cache.valid = false; /* another dict or key from now on */
    for(unsigned other = 0; other < rb->nstate; other++) {
        const RegionReg* o = &rb->st[other];
        if(other != reg && o->type == RT_COPY && o->pending && (unsigned)o->ival == reg) region_flush(rb, other);
    }
}

static void region_retire(RegionBuild* rb, unsigned reg) {
    const RegionReg* r = &rb->st[reg];
    if(r->type != RT_VOBJ || !r->pending) return;
    const RegionVirtual* v = &rb->vrec[r->ival];
    if(v->fresh == JIT_INVALID_VALUE || v->home != (int16_t)reg) return;
    for(unsigned other = 0; other < rb->nstate; other++) {
        if(other != reg && rb->st[other].pending && rb->st[other].type == RT_VOBJ && rb->st[other].ival == r->ival) {
            region_flush(rb, reg);
            return;
        }
    }
}

static bool region_header_phi(const RegionBuild* rb, unsigned reg);

static void region_write(RegionBuild* rb, unsigned dst, JitValueId value, uint8_t type) {
    region_unshare(rb, dst);
    region_retire(rb, dst);
    RegionReg* r = &rb->st[dst];
    if(r->pending) rb->deferred++; /* superseded before anything observed it */
    r->type = type;
    r->ival = type == RT_FLOAT ? JIT_INVALID_VALUE : value;
    r->fval = type == RT_FLOAT ? value : JIT_INVALID_VALUE;
    r->pending = true;
    r->raw = RT_NONE;
    r->carried = false;
    if(region_alias(rb, dst)) region_flush(rb, dst);
    /* A local the loop writes back on every backedge anyway (no header phi
     * carries it): written now, its value need not stay live until then. */
    else if(rb->body_store && (type == RT_INT || type == RT_FLOAT || type == RT_BOOL) &&
            dst < (unsigned)rb->code->nregs && region_survives(rb, dst) && !region_header_phi(rb, dst) &&
            dst != rb->range_var && !rb->header_dead[dst])
        region_flush(rb, dst);
}

/* `dst` names the virtual object `src` names: pending while it is (both are
 * then built once, together); already in memory, it is copied there. */
static void region_alias_virtual(RegionBuild* rb, unsigned dst, unsigned src) {
    if(dst == src) return;
    region_unshare(rb, dst);
    region_retire(rb, dst);
    const RegionReg r = rb->st[src];
    if(r.pending) {
        region_write(rb, dst, r.ival, RT_VOBJ);
        return;
    }
    if(rb->st[dst].pending) rb->deferred++;
    region_copy_state(rb, dst, src);
    rb->st[dst] = r;
}

static bool region_observable(const RegionBuild* rb, int pc, unsigned reg) {
    return region_survives(rb, reg) || temp_read_later(rb->code, rb->entry, pc, reg);
}

/* Resume state for an exit at `pc`: the pending writes the interpreter can observe there. */
static JitStateId region_state(RegionBuild* rb, const RegionReg* st, int pc) {
    JitValueId values[4 * TINYJIT_REGION_STATE];
    uint32_t regs[4 * TINYJIT_REGION_STATE];
    uint32_t count = 0;
    /* Inside an inlined call's window the interpreter redoes the whole call:
     * the window writes only its own registers, so the state is the one at its
     * start (guards there also carry the start as their source PC). */
    if(rb->window_start >= 0) pc = rb->window_start;
    const unsigned nregs = (unsigned)rb->code->nregs;
    /* Copies of registers (RT_COPY): their sources are never pending, so the
     * stub copies them last, from memory. */
    uint32_t copies[TINYJIT_REGION_STATE], ncopies = 0;
    bool flag_added = false;
    for(unsigned reg = 0; reg < rb->nstate; reg++) {
        const RegionReg* r = &st[reg];
        if(region_is_flag(rb, reg)) continue;
        if(!r->pending || r->type == RT_VOBJ || !region_observable(rb, pc, reg)) continue;
        if(r->carried && rb->lazy[reg] && r->type == RT_INT && reg < nregs && rb->flag_slot >= 0 &&
           st[rb->flag_slot].ival != JIT_INVALID_VALUE) {
            /* Stored only when the loop has iterated (see RegionBuild::lazy). */
            if(!flag_added) {
                values[count] = st[rb->flag_slot].ival;
                regs[count++] = TINYJIT_EXIT_FLAG;
                flag_added = true;
            }
            values[count] = r->ival;
            regs[count++] = reg | TINYJIT_EXIT_IF_ITERATED;
            continue;
        }
        if(r->type == RT_COPY) {
            const unsigned dst = reg < nregs ? reg : (reg - nregs) | TINYJIT_EXIT_GLOBAL;
            const unsigned src = (unsigned)r->ival;
            copies[ncopies++] = TINYJIT_EXIT_COPY | dst | ((src < nregs ? src : src - nregs) << 16) |
                                (src < nregs ? 0u : TINYJIT_EXIT_COPY_GLOBAL);
            continue;
        }
        if(region_is_range(rb, reg)) {
            /* The iterator's current: the interpreter's FOR_RANGE goes on from it. */
            if(reg - rb->range_base != RANGE_CUR || r->type != RT_INT) continue;
            if(rb->range_kind == RANGE_ITER_RANGE && pc != rb->first && r->ival == rb->range_next &&
               rb->range_cur != JIT_INVALID_VALUE && rb->range_step != JIT_INVALID_VALUE) {
                /* In the body: the stub adds the step to the current the iteration
                 * started from, so the advance need not be computed before the exit. */
                values[count] = rb->range_step;
                regs[count++] = TINYJIT_EXIT_RANGE | TINYJIT_EXIT_RANGE_STEP;
                values[count] = rb->range_cur;
                regs[count++] = TINYJIT_EXIT_RANGE | TINYJIT_EXIT_RANGE_ADVANCE | (unsigned)rb->range_reg |
                                ((uint32_t)rb->range_kind << 17);
                continue;
            }
            values[count] = r->ival;
            regs[count++] = TINYJIT_EXIT_RANGE | (unsigned)rb->range_reg | ((uint32_t)rb->range_kind << 17);
            continue;
        }
        const unsigned at = reg < nregs ? reg : (reg - nregs) | TINYJIT_EXIT_GLOBAL;
        if(r->type == RT_RAW) {
            values[count] = r->ival;
            regs[count++] = at | (4u << 8);
            values[count] = r->fval;
            regs[count++] = at | ((r->raw == RT_FLOAT ? 6u : 5u) << 8);
            continue;
        }
        values[count] = region_value(r);
        regs[count++] = at | ((r->type == RT_FLOAT ? 2u : r->type == RT_BOOL ? 1u : 0u) << 8);
    }
    /* Virtual objects the interpreter can observe: every field into the
     * scratch area first (the builds call out), then one build per object into
     * its first observable state, and copies into the others. */
    bool done[TINYJIT_REGION_MAX_VIRTUALS] = {false};
    uint32_t builds[TINYJIT_REGION_STATE], nbuilds = 0, scratch = 0;
    for(unsigned reg = 0; reg < rb->nstate; reg++) {
        const RegionReg* r = &st[reg];
        if(!r->pending || r->type != RT_VOBJ || !region_observable(rb, pc, reg)) continue;
        const int rec = (int)r->ival;
        if(done[rec]) continue;
        done[rec] = true;
        const RegionVirtual* v = &rb->vrec[rec];
        const unsigned nfields = rb->data.vplans[v->plan].nfields;
        const bool conditional = v->fresh != JIT_INVALID_VALUE;
        unsigned target = reg;
        if(conditional) {
            /* A carried object is built into its home only when fresh; its
             * aliases copy the home either way (see region_store_set). */
            if(v->home < 0 || st[v->home].type != RT_VOBJ || (int)st[v->home].ival != rec || !st[v->home].pending) {
                rb->overflow = true;
                continue;
            }
            target = (unsigned)v->home;
        }
        if(scratch + nfields + (conditional ? 1u : 0u) > TINYJIT_REGION_SCRATCH) {
            rb->overflow = true;
            continue;
        }
        for(unsigned i = 0; i < nfields; i++) {
            values[count] = v->field[i];
            regs[count++] = TINYJIT_EXIT_ARG | (scratch + i) |
                            ((v->ftype[i] == RT_FLOAT ? 2u : v->ftype[i] == RT_BOOL ? 1u : 0u) << 8);
        }
        if(conditional) {
            values[count] = v->fresh;
            regs[count++] = TINYJIT_EXIT_ARG | (scratch + nfields);
        }
        const unsigned at = target < nregs ? target : (target - nregs) | TINYJIT_EXIT_GLOBAL;
        builds[nbuilds++] = TINYJIT_EXIT_BUILD | at | ((conditional ? 1u : 0u) << 8) | ((uint32_t)v->plan << 16) |
                            (scratch << 24);
        scratch += nfields + (conditional ? 1u : 0u);
        /* Copies into the record's other observable states. */
        for(unsigned other = 0; other < rb->nstate; other++) {
            const RegionReg* o = &st[other];
            if(other == target || !o->pending || o->type != RT_VOBJ || (int)o->ival != rec ||
               !region_observable(rb, pc, other))
                continue;
            const unsigned dst = other < nregs ? other : (other - nregs) | TINYJIT_EXIT_GLOBAL;
            const unsigned src = target < nregs ? target : (target - nregs);
            builds[nbuilds++] = TINYJIT_EXIT_COPY | dst | (src << 16) | (target < nregs ? 0u : TINYJIT_EXIT_COPY_GLOBAL);
        }
    }
    for(uint32_t i = 0; i < nbuilds; i++) {
        values[count] = rb->dummy;
        regs[count++] = builds[i];
    }
    for(uint32_t i = 0; i < ncopies; i++) {
        values[count] = rb->dummy;
        regs[count++] = copies[i];
    }
    if(count == 0) return JIT_INVALID_STATE;
    const JitStateId state = jit_region_add_state(rb->region, pc, values, count, NULL, 0);
    while((JitStateId)rb->exit_offset.length < state) FrontendArena__push(uint32_t, rb->arena, &rb->exit_offset, 0u);
    FrontendArena__push(uint32_t, rb->arena, &rb->exit_offset, (uint32_t)rb->exit_regs.length);
    for(uint32_t i = 0; i < count; i++) FrontendArena__push(uint32_t, rb->arena, &rb->exit_regs, regs[i]);
    return state;
}
static JitInst* region_def(RegionBuild* rb, JitValueId value) {
    return jit_region_inst(rb->region, jit_region_value(rb->region, value)->def);
}

static JitTypeInfo region_type(uint8_t type) {
    return type == RT_FLOAT ? jit_type_exact(JIT_TYPE_F64, JIT_KNOWN_FLOAT)
           : type == RT_BOOL ? jit_type_exact(JIT_TYPE_BOOL, JIT_KNOWN_BOOL)
                             : jit_type_exact(JIT_TYPE_I64, JIT_KNOWN_INT);
}

static JitValueId region_load(RegionBuild* rb, unsigned reg, uint32_t expected, uint8_t type, JitStateId state) {
    JitImmediate imm = {.u32 = expected};
    const bool global = region_is_global(rb, reg);
    const JitValueId value = jit_builder_emit_value(rb->builder, global ? JIT_OP_LOAD_SLOT : JIT_OP_GUARDED_REG,
                                                    region_type(type), NULL, 0, imm,
                                                    global ? reg - (unsigned)rb->code->nregs : reg);
    region_def(rb, value)->resume_state = state;
    return value;
}

static JitValueId region_guarded(RegionBuild* rb, unsigned reg, py_Type expected, bool f64, int pc) {
    region_flush(rb, reg); /* the guard reads the register's memory */
    return region_load(rb, reg, (uint32_t)expected, f64 ? RT_FLOAT : RT_INT, region_state(rb, rb->st, pc));
}

/* A pending copy read as a number: its source is checked and read (no copy
 * through memory), and the copy holds that number from then on, still unwritten. */
static JitValueId region_copied_number(RegionBuild* rb, unsigned reg, JitValueId value, uint8_t type) {
    rb->st[reg] = (RegionReg){type == RT_FLOAT ? JIT_INVALID_VALUE : value, type == RT_FLOAT ? value : JIT_INVALID_VALUE,
                              type, true, RT_NONE, false};
    if(region_alias(rb, reg)) region_flush(rb, reg);
    return value;
}

static JitValueId region_int(RegionBuild* rb, unsigned reg, int pc) {
    RegionReg* r = &rb->st[reg];
    if(r->type == RT_INT && r->ival != JIT_INVALID_VALUE) return r->ival;
    if(r->type == RT_COPY && r->pending && (unsigned)r->ival != reg)
        return region_copied_number(rb, reg, region_int(rb, (unsigned)r->ival, pc), RT_INT);
    const JitValueId f = r->type == RT_INT ? r->fval : JIT_INVALID_VALUE;
    const JitValueId value = region_guarded(rb, reg, tp_int, false, pc);
    *r = (RegionReg){value, f, RT_INT, false, RT_NONE, false};
    return value;
}

/* An F64 operand; `expected` is the profiled exact type of an unknown register. */
static JitValueId region_float(RegionBuild* rb, unsigned reg, py_Type expected, int pc) {
    RegionReg* r = &rb->st[reg];
    if((r->type == RT_FLOAT || r->type == RT_INT) && r->fval != JIT_INVALID_VALUE) return r->fval;
    if(r->type == RT_INT && r->ival != JIT_INVALID_VALUE) {
        /* The F64 view of an int held in a machine register: convert it there. */
        JitImmediate zero = {0};
        r->fval = jit_builder_emit_value(rb->builder, JIT_OP_I64_TO_F64, region_type(RT_FLOAT), &r->ival, 1, zero, 0);
        return r->fval;
    }
    if(r->type == RT_INT) {
        /* Convert through memory (an int known only there). */
        r->fval = region_guarded(rb, reg, tp_int, true, pc);
        return r->fval;
    }
    const JitValueId value = region_guarded(rb, reg, expected, true, pc);
    *r = expected == tp_int ? (RegionReg){JIT_INVALID_VALUE, value, RT_INT, false, RT_NONE, false}
                            : (RegionReg){JIT_INVALID_VALUE, value, RT_FLOAT, false, RT_NONE, false};
    return value;
}

/* Identity comparisons must not turn a known int into a float. */
static JitValueId region_exact_float(RegionBuild* rb, unsigned reg, int pc) {
    RegionReg* r = &rb->st[reg];
    if(r->type == RT_FLOAT && r->fval != JIT_INVALID_VALUE) return r->fval;
    if(r->type == RT_COPY && r->pending && (unsigned)r->ival != reg)
        return region_copied_number(rb, reg, region_exact_float(rb, (unsigned)r->ival, pc), RT_FLOAT);
    const JitValueId value = region_guarded(rb, reg, tp_float, true, pc);
    *r = (RegionReg){JIT_INVALID_VALUE, value, RT_FLOAT, false, RT_NONE, false};
    return value;
}

/* Raising operations stay even when dead: a value-less keep-alive use. */
static void region_keep(RegionBuild* rb, JitValueId value) {
    JitImmediate zero = {0};
    const JitInstId keep = jit_builder_emit(rb->builder, JIT_OP_SAFEPOINT, jit_type_unknown(JIT_TYPE_VOID),
                                            &value, 1, zero, 0);
    jit_region_inst(rb->region, keep)->effects = JIT_EFFECT_NONE;
}

static bool region_numeric(RegionBuild* rb, int pc, RegBytecode word) {
    const RegOpcode op = RBC_OP(word);
    const unsigned dst = RBC_A(word), lhs = RBC_B(word), rhs = RBC_C(word);
    const unsigned nregs = (unsigned)rb->code->nregs;
    const bool floating = rb->kind[pc] == TINYJIT_SITE_FLOAT_ISLAND;
    const bool immediate = is_arith_i8(op) || is_compare_i8(op);
    py_Type types[2] = {tp_int, tp_int};
    if(floating && is_identity_op(op)) types[0] = types[1] = tp_float;
    else if(floating && !profile_float_inputs(rb->code, pc, op, types)) return false;
    if(dst >= nregs || lhs >= nregs || (!immediate && rhs >= nregs)) return false;
    const JitOpcode mir_op = numeric_mir_opcode(op, floating);
    if(mir_op == JIT_OP_NOP) return false;
    JitValueId inputs[2];
    inputs[0] = floating ? (is_identity_op(op) ? region_exact_float(rb, lhs, pc)
                                               : region_float(rb, lhs, types[0], pc))
                         : region_int(rb, lhs, pc);
    if(immediate) {
        inputs[1] = floating ? jit_builder_const_f64(rb->builder, (double)(int8_t)rhs)
                             : jit_builder_const_i64(rb->builder, (int8_t)rhs);
    } else {
        inputs[1] = floating ? (is_identity_op(op) ? region_exact_float(rb, rhs, pc)
                                                   : region_float(rb, rhs, types[1], pc))
                             : region_int(rb, rhs, pc);
    }
    const JitStateId state = mir_op_can_exit(mir_op) ? region_state(rb, rb->st, pc) : JIT_INVALID_STATE;
    const uint8_t type = is_boolean_result(op) ? RT_BOOL : floating ? RT_FLOAT : RT_INT;
    JitImmediate zero = {0};
    const JitValueId result = jit_builder_emit_value(rb->builder, mir_op, region_type(type), inputs, 2, zero, 0);
    region_def(rb, result)->resume_state = state;
    if(mir_op == JIT_OP_POW_F64) mark_pow_fast(rb->region, result, inputs[1]);
    if(mir_op_can_raise(mir_op)) region_keep(rb, result);
    region_write(rb, dst, result, type);
    return true;
}

/* NEG with a canonical __neg__: the interpreter dispatches the method, so the
 * class state checked now is guarded by type_version (as in emit_neg()). */
static bool region_neg(RegionBuild* rb, int pc, RegBytecode word) {
    const unsigned dst = RBC_A(word), src = RBC_B(word);
    const py_Type type = region_neg_type(rb->code, pc);
    if(type == 0) return false;
    region_load(rb, 0, TINYJIT_VERSION_CHECK, RT_INT, region_state(rb, rb->st, pc));
    const bool floating = type == tp_float;
    const JitValueId input = floating ? region_float(rb, src, tp_float, pc) : region_int(rb, src, pc);
    /* INT64_MIN has no native negation: the interpreter handles it. */
    const JitStateId state = floating ? JIT_INVALID_STATE : region_state(rb, rb->st, pc);
    JitImmediate zero = {0};
    const JitValueId result = jit_builder_emit_value(rb->builder, floating ? JIT_OP_NEG_F64 : JIT_OP_NEG_I64,
                                                     region_type(floating ? RT_FLOAT : RT_INT), &input, 1, zero, 0);
    region_def(rb, result)->resume_state = state;
    region_write(rb, dst, result, floating ? RT_FLOAT : RT_INT);
    return true;
}

/* The slot index of global `name` of namespace `dict`, adding it (-1: too
 * many distinct globals in one region, or another namespace). */
static int region_global_add_name(RegionBuild* rb, py_Name name, NameDict* dict, bool nonlocal) {
    for(int k = 0; k < rb->global_count; k++) {
        if(rb->global_name[k] != name) continue;
        if(rb->data.globals[k].dict != dict) return -1;
        rb->global_nonlocal[k] |= nonlocal;
        return k;
    }
    if(rb->global_count == TINYJIT_REGION_MAX_GLOBALS || dict == NULL) return -1;
    const int k = rb->global_count++;
    rb->global_name[k] = name;
    rb->global_nonlocal[k] = nonlocal;
    rb->data.globals[k] = (TinyRegionGlobal){dict, name, NULL, 0};
    return k;
}

/* The slot index of the module global the instruction at `pc` names, adding it. */
static int region_global_add(RegionBuild* rb, int pc) {
    const RegBytecode word = c11__getitem(RegBytecode, &rb->code->code, pc);
    const py_Name name = c11__getitem(py_Name, &rb->source->names, RBC_BX(word));
    const RegOpcode op = RBC_OP(word);
    const bool nonlocal = op == RBC_LOAD_NONLOCAL || op == RBC_LOAD_NONLOCAL_IC || op == RBC_LOAD_NONLOCAL_CALL_IC;
    return region_global_add_name(rb, name, region_global_dict(rb->code, rb->source, pc, NULL), nonlocal);
}

static int region_global_slot(const RegionBuild* rb, int pc) {
    const py_Name name = c11__getitem(py_Name, &rb->source->names, RBC_BX(c11__getitem(RegBytecode, &rb->code->code, pc)));
    for(int k = 0; k < rb->global_count; k++)
        if(rb->global_name[k] == name) return k;
    return -1;
}

/* Resolve every global slot on entering the region at `pc` (the preheader or a
 * side entry): code outside the region may have changed the namespace. */
static void region_global_slots(RegionBuild* rb, int pc) {
    jit_builder_set_source(rb->builder, pc, -1);
    /* Inlined calls: the VM limits a real call would check, once per entry
     * (nothing inside the region changes them). */
    if(rb->inline_frame != 0) {
        JitImmediate frame = {.u32 = rb->inline_frame};
        jit_builder_emit(rb->builder, JIT_OP_INLINE_CHECK, jit_type_unknown(JIT_TYPE_VOID), NULL, 0, frame, 0);
    }
    /* A global function whose calls are inlined (or class whose instances are
     * constructed) is also checked here: the region never writes it. */
    for(int k = 0; k < rb->global_count; k++) {
        JitImmediate zero = {0};
        jit_builder_emit(rb->builder, JIT_OP_GLOBAL_SLOT, jit_type_unknown(JIT_TYPE_VOID), NULL, 0, zero,
                         (uint32_t)k | (rb->global_nonlocal[k] ? 1u << 16 : 0u));
    }
}
/* A register overwritten without the region holding its new value (memory
 * has it, or an inlined call's window never materializes it). */
static void region_forget(RegionBuild* rb, unsigned reg) {
    region_unshare(rb, reg);
    region_retire(rb, reg);
    if(rb->st[reg].pending) rb->deferred++;
    rb->st[reg] = (RegionReg){JIT_INVALID_VALUE, JIT_INVALID_VALUE, RT_NONE, false, RT_NONE, false};
}

/*
 * LOAD_GLOBAL/LOAD_NONLOCAL (a numeric module global) and STORE_GLOBAL: moves
 * between a register and the global's pseudo-register. Stores of numbers stay
 * pending (written back at exits); loads use the value the region holds, or
 * read the slot under a type guard.
 */
static int region_global(RegionBuild* rb, int pc, RegBytecode word) {
    const unsigned a = RBC_A(word), nregs = (unsigned)rb->code->nregs;
    const int k = region_global_slot(rb, pc);
    if(k < 0 || a >= nregs) return -1;
    const unsigned g = nregs + (unsigned)k;
    const bool store = RBC_OP(word) == RBC_STORE_GLOBAL;
    const unsigned dst = store ? g : a, src = store ? a : g;
    RegionReg* r = &rb->st[src];
    /* Numbers move as values; a virtual object as another name for it. */
    if(r->type == RT_VOBJ) {
        region_alias_virtual(rb, dst, src);
        return 0;
    }
    if((r->type == RT_INT || r->type == RT_BOOL || r->type == RT_FLOAT) && region_value(r) != JIT_INVALID_VALUE) {
        const RegionReg value = *r;
        region_write(rb, dst, region_value(&value), value.type);
        if(value.type == RT_INT) rb->st[dst].fval = value.fval;
        if(store && rb->range_reg >= 0 && pc == rb->first + 1 && a == rb->range_item_dead) {
            /* Nothing reads the iterated value's register any more. */
            region_unshare(rb, a);
            rb->st[a] = (RegionReg){JIT_INVALID_VALUE, JIT_INVALID_VALUE, RT_NONE, false, RT_NONE, false};
            rb->deferred++;
        }
        return 0;
    }
    if(store) {
        /* An int or float known only in memory (a loop variable): load it once. */
        if(r->type == RT_INT || r->type == RT_FLOAT) {
            const JitValueId value = r->type == RT_INT ? region_int(rb, a, pc) : region_exact_float(rb, a, pc);
            region_write(rb, g, value, r->type);
            return 0;
        }
        /* Any other value: copy the register into the slot now. */
        region_flush(rb, a);
        region_unshare(rb, g);
        JitImmediate kind = {.u32 = 3u | (a << 8)};
        jit_builder_emit(rb->builder, JIT_OP_STORE_SLOT, jit_type_unknown(JIT_TYPE_VOID), NULL, 0, kind, (uint32_t)k);
        if(rb->st[g].pending) rb->deferred++;
        rb->st[g] = rb->st[a];
        rb->st[g].pending = false;
        return 0;
    }
    /* The slot's value, with the type it is speculated to have; another type
     * resumes the interpreter at this load. */
    const uint8_t type = region_global_type(rb->code, rb->source, pc);
    if(type == RT_NONE) {
        /* Not a number in the slot: another name for it, copied into the
         * register only if something observes the register. */
        if(rb->st[g].type == RT_NONE && !rb->st[g].pending && !region_alias(rb, a)) {
            region_unshare(rb, a);
            region_retire(rb, a);
            if(rb->st[a].pending) rb->deferred++;
            rb->st[a] = (RegionReg){(JitValueId)g, JIT_INVALID_VALUE, RT_COPY, true, RT_NONE, false};
            return 0;
        }
        /* Otherwise copy the slot into the register now. */
        region_flush(rb, g);
        region_forget(rb, a);
        JitImmediate copy = {.u32 = TINYJIT_COPY_SLOT};
        const JitInstId inst = jit_builder_emit(rb->builder, JIT_OP_LOAD_SLOT, jit_type_unknown(JIT_TYPE_VOID), NULL, 0,
                                                copy, (uint32_t)k | (a << 8));
        jit_region_inst(rb->region, inst)->effects |= JIT_EFFECT_WRITE_RUNTIME | JIT_EFFECT_BARRIER;
        return 0;
    }
    const JitValueId value = type == RT_INT ? region_int(rb, g, pc) : region_exact_float(rb, g, pc);
    region_write(rb, a, value, type);
    return 0;
}

/* The region's index of a field plan (shared by equal ones), or -1. */
static int region_field_index(RegionBuild* rb, const TinyRegionField* field) {
    TinyRegionData* data = &rb->data;
    for(uint32_t i = 0; i < data->field_count; i++) {
        const TinyRegionField* f = &data->fields[i];
        if(f->type == field->type && f->slot == field->slot && f->shape == field->shape && f->version == field->version)
            return (int)i;
    }
    if(data->field_count == TINYJIT_REGION_MAX_FIELDS) return -1;
    data->fields[data->field_count] = *field;
    return (int)data->field_count++;
}

/* LOAD_FIELD of the instance in state index `reg` (a register, or a global's slot). */
static JitValueId region_emit_load_field(RegionBuild* rb, unsigned reg, int field, uint8_t type, bool checked) {
    const unsigned nregs = (unsigned)rb->code->nregs;
    JitImmediate imm = {.u64 = (uint64_t)(uint32_t)field |
                               ((uint64_t)(uint16_t)(type == RT_FLOAT ? tp_float : tp_int) << 32) |
                               (checked ? TINYJIT_FIELD_CHECKED : 0)};
    return jit_builder_emit_value(rb->builder, JIT_OP_LOAD_FIELD, region_type(type), NULL, 0, imm,
                                  region_is_global(rb, reg) ? 0x100u | (reg - nregs) : reg);
}

/* Is the instance in `reg`, read through `field`, checked on entry instead
 * (region_entry_checks)? So when no Python code runs inside and the region
 * never writes `reg` (a local or a global): nothing in between can replace
 * it or change its class, shape or the type_version; the field's value is
 * still checked at each read. */
static bool region_entry_object(RegionBuild* rb, unsigned reg, int field) {
    if(!rb->no_python || (reg >= (unsigned)rb->code->temp_base && !region_is_global(rb, reg)) ||
       reg >= TINYJIT_REGION_STATE || rb->written[reg] || rb->st[reg].pending || rb->st[reg].type != RT_NONE)
        return false;
    const TinyRegionField* f = &rb->data.fields[field];
    for(int i = 0; i < rb->entry_object_count; i++) {
        if(rb->entry_object_reg[i] != reg) continue;
        const TinyRegionField* g = &rb->data.fields[rb->entry_object_field[i]];
        return g->type == f->type && g->shape == f->shape;
    }
    if(rb->entry_object_count >= TINYJIT_REGION_ENTRY_METHODS) return false;
    rb->entry_object_reg[rb->entry_object_count] = reg;
    rb->entry_object_field[rb->entry_object_count++] = field;
    rb->entry_version = true;
    return true;
}

/* A numeric field of the instance in register `reg` (in memory), of RT type `type`. */
static JitValueId region_load_field(RegionBuild* rb, unsigned reg, int field, uint8_t type, int pc) {
    const RegionReg* r = &rb->st[reg];
    if(r->type == RT_VOBJ) {
        /* A field of a virtual object: its value, when the read's plan is the
         * object's class and shape (else the object is built and read). */
        const RegionVirtual* v = &rb->vrec[r->ival];
        const TinyVirtualPlan* plan = &rb->data.vplans[v->plan];
        const TinyRegionField* f = &rb->data.fields[field];
        for(int i = 0; f->type == plan->type && f->shape == plan->shape && i < plan->nfields; i++) {
            if(plan->slots[i] != f->slot) continue;
            if(v->ftype[i] == type) return v->field[i];
            if(v->ftype[i] == RT_INT && type == RT_FLOAT) {
                JitImmediate zero = {0};
                return jit_builder_emit_value(rb->builder, JIT_OP_I64_TO_F64, region_type(RT_FLOAT), &v->field[i], 1,
                                              zero, 0);
            }
            break;
        }
    }
    reg = region_source(rb, reg); /* a copy reads its source */
    region_flush(rb, reg);
    const JitValueId value = region_emit_load_field(rb, reg, field, type, region_entry_object(rb, reg, field));
    region_def(rb, value)->resume_state = region_state(rb, rb->st, pc);
    return value;
}

/* Any value of a field of the instance in register `a`, copied into R[A]
 * (LOAD_ATTR is in place), as a subscript copies a non-numeric item: the
 * checked slot address (LOAD_FIELD with no type), then the copy. A failed
 * check resumes before the copy, the object still in R[A]. */
static void region_copy_field(RegionBuild* rb, unsigned a, int field, int pc) {
    const unsigned object = region_source(rb, a); /* a copy reads its source */
    region_flush(rb, object);
    const JitStateId state = region_state(rb, rb->st, pc);
    const unsigned nregs = (unsigned)rb->code->nregs;
    JitImmediate slot = {.u64 = (uint64_t)(uint32_t)field |
                                (region_entry_object(rb, object, field) ? TINYJIT_FIELD_CHECKED : 0)};
    const JitValueId addr = jit_builder_emit_value(rb->builder, JIT_OP_LOAD_FIELD, region_type(RT_INT), NULL, 0, slot,
                                                   region_is_global(rb, object) ? 0x100u | (object - nregs) : object);
    region_def(rb, addr)->resume_state = state;
    region_unshare(rb, a);
    region_retire(rb, a);
    JitImmediate copy = {.u32 = 0};
    const JitInstId load = jit_builder_emit(rb->builder, JIT_OP_ITEM_LOAD, jit_type_unknown(JIT_TYPE_VOID), &addr, 1, copy, a);
    jit_region_inst(rb->region, load)->effects |= JIT_EFFECT_WRITE_RUNTIME | JIT_EFFECT_BARRIER;
    if(rb->st[a].pending) rb->deferred++;
    rb->st[a] = (RegionReg){JIT_INVALID_VALUE, JIT_INVALID_VALUE, RT_NONE, false, RT_NONE, false};
}

/* The region's virtual plan for instances of `type` built by construction
 * plan `cplan` (its __init__'s), or -1. */
static int region_vplan(RegionBuild* rb, py_Type type, const JitEaVirtual* cplan) {
    TinyRegionData* data = &rb->data;
    if(cplan->field_count > TINYJIT_VIRTUAL_FIELDS) return -1;
    for(uint32_t i = 0; i < data->vplan_count; i++)
        if(data->vplans[i].type == type) return (int)i;
    if(data->vplan_count == TINYJIT_REGION_MAX_VPLANS) return -1;
    TinyVirtualPlan* plan = &data->vplans[data->vplan_count];
    plan->type = type;
    plan->nfields = cplan->field_count;
    ShapeArena* arena = tinypy_type_shape_arena(type);
    if(arena == NULL) return -1;
    Shape* shape = ShapeArena__root(arena);
    for(int i = 0; i < cplan->field_count; i++) {
        plan->names[i] = cplan->fields[i].name;
        shape = ShapeArena__transition(arena, shape, cplan->fields[i].name);
    }
    plan->shape = shape;
    for(int i = 0; i < cplan->field_count; i++) {
        const int slot = Shape__lookup(shape, plan->names[i]);
        if(slot < 0) return -1;
        plan->slots[i] = (uint16_t)slot;
    }
    return (int)data->vplan_count++;
}

/* The region's virtual plan for lists or tuples (`type`) of `n` items, or -1. */
static int region_seq_plan(RegionBuild* rb, py_Type type, unsigned n) {
    TinyRegionData* data = &rb->data;
    if(n == 0 || n > TINYJIT_VIRTUAL_FIELDS) return -1;
    for(uint32_t i = 0; i < data->vplan_count; i++)
        if(data->vplans[i].type == type && data->vplans[i].shape == NULL && data->vplans[i].nfields == n) return (int)i;
    if(data->vplan_count == TINYJIT_REGION_MAX_VPLANS) return -1;
    TinyVirtualPlan* plan = &data->vplans[data->vplan_count];
    memset(plan, 0, sizeof(*plan));
    plan->type = type;
    plan->nfields = (uint8_t)n;
    for(unsigned i = 0; i < n; i++) plan->slots[i] = (uint16_t)i;
    return (int)data->vplan_count++;
}

/* A virtual list or tuple's plan (NULL for instances). */
static const TinyVirtualPlan* region_seq_of(const RegionBuild* rb, const RegionReg* r) {
    if(r->type != RT_VOBJ) return NULL;
    const TinyVirtualPlan* plan = &rb->data.vplans[rb->vrec[r->ival].plan];
    return (plan->type == tp_list || plan->type == tp_tuple) && plan->shape == NULL ? plan : NULL;
}

/* Reads (and list writes) of a virtual list/tuple stand for its builtin
 * __getitem__/__setitem__: checked now, and by type_version when it runs
 * (once per entry when the region runs no Python code, else here). */
static bool region_seq_access(RegionBuild* rb, py_Type type, bool store, int pc) {
    py_ItemRef method = tinypy_tpfindmagic(tinypy_typeinfo(type), store ? __setitem__ : __getitem__);
    const py_CFunction native = type == tp_list ? (store ? tinypy_list__setitem__ : tinypy_list__getitem__)
                                                : (store ? NULL : tinypy_tuple__getitem__);
    if(native == NULL || method == NULL || method->type != tp_nativefunc || method->_cfunc != native) return false;
    if(rb->no_python) rb->entry_version = true;
    else region_load(rb, 0, TINYJIT_VERSION_CHECK, RT_INT, region_state(rb, rb->st, pc));
    return true;
}

/* A constant int index (an I64 constant in the region), normalized against
 * `n` items; false when not constant or out of range. */
static bool region_const_index(RegionBuild* rb, unsigned reg, unsigned n, unsigned* out) {
    const RegionReg* r = &rb->st[reg];
    if(r->type != RT_INT || r->ival == JIT_INVALID_VALUE) return false;
    const JitInst* def = region_def(rb, r->ival);
    if(def == NULL || def->op != JIT_OP_CONST_I64) return false;
    int64_t index = def->imm.i64;
    if(index < 0) index += (int64_t)n;
    if(index < 0 || index >= (int64_t)n) return false;
    *out = (unsigned)index;
    return true;
}

/* BUILD_LIST/BUILD_TUPLE A, B, C of numbers: a virtual object (items as fields). */
static bool region_build_seq(RegionBuild* rb, RegBytecode word) {
    const unsigned a = RBC_A(word), b = RBC_B(word), n = RBC_C(word), nregs = (unsigned)rb->code->nregs;
    const py_Type type = RBC_OP(word) == RBC_BUILD_LIST ? tp_list : tp_tuple;
    if(a >= nregs || b + n > nregs || rb->vrec_count == TINYJIT_REGION_MAX_VIRTUALS) return false;
    RegionVirtual v;
    memset(&v, 0, sizeof(v));
    for(unsigned i = 0; i < n; i++) {
        const RegionReg* r = &rb->st[b + i];
        if((r->type != RT_INT && r->type != RT_FLOAT && r->type != RT_BOOL) || region_value(r) == JIT_INVALID_VALUE)
            return false;
        v.field[i] = region_value(r);
        v.ftype[i] = r->type;
    }
    const int plan = region_seq_plan(rb, type, n);
    if(plan < 0) return false;
    v.plan = (uint8_t)plan;
    v.fresh = JIT_INVALID_VALUE;
    v.home = -1;
    const int rec = rb->vrec_count++;
    rb->vrec[rec] = v;
    region_write(rb, a, (JitValueId)rec, RT_VOBJ);
    rb->virtuals_made++;
    return true;
}

/*
 * R[B][R[C]] = R[A] on a virtual list with a constant index and a number: a
 * new version of its record (states saved before keep the old one) that every
 * state naming the object now names.
 */
static bool region_seq_store(RegionBuild* rb, int pc, RegBytecode word) {
    const unsigned a = RBC_A(word), b = RBC_B(word), c = RBC_C(word), nregs = (unsigned)rb->code->nregs;
    if(a >= nregs || b >= nregs || c >= nregs) return false;
    const TinyVirtualPlan* plan = region_seq_of(rb, &rb->st[b]);
    const RegionReg* value = &rb->st[a];
    unsigned index;
    if(plan == NULL || plan->type != tp_list || !region_const_index(rb, c, plan->nfields, &index) ||
       (value->type != RT_INT && value->type != RT_FLOAT && value->type != RT_BOOL) ||
       region_value(value) == JIT_INVALID_VALUE || rb->vrec_count == TINYJIT_REGION_MAX_VIRTUALS)
        return false;
    if(!region_seq_access(rb, tp_list, true, pc)) return false;
    const int old = (int)rb->st[b].ival;
    RegionVirtual v = rb->vrec[old];
    if(v.fresh != JIT_INVALID_VALUE) return false; /* carried objects keep one record */
    /* Once any name has it in memory (built at a join), the real list must change. */
    for(unsigned reg = 0; reg < rb->nstate; reg++)
        if(rb->st[reg].type == RT_VOBJ && (int)rb->st[reg].ival == old && !rb->st[reg].pending) return false;
    v.field[index] = region_value(value);
    v.ftype[index] = value->type;
    const int rec = rb->vrec_count++;
    rb->vrec[rec] = v;
    for(unsigned reg = 0; reg < rb->nstate; reg++)
        if(rb->st[reg].type == RT_VOBJ && (int)rb->st[reg].ival == old) rb->st[reg].ival = (JitValueId)rec;
    return true;
}

/*
 * list[int] = value in a region: ITEM_ADDR's checked item address (as for
 * a read: its type and version checks once per entry when they can be),
 * then ITEM_STORE writes a number from its register or copies a value from
 * memory. False (nothing emitted) unless region_store_list_site said so.
 */
static bool region_list_store(RegionBuild* rb, int pc, RegBytecode word) {
    const unsigned a = RBC_A(word), b = RBC_B(word), c = RBC_C(word), nregs = (unsigned)rb->code->nregs;
    if(a >= nregs || b >= nregs || c >= nregs || !region_store_list_site(rb->code, rb->source, pc)) return false;
    if(!region_seq_access(rb, tp_list, true, pc)) return false; /* the builtin __setitem__ */
    if(rb->st[b].type == RT_VOBJ) region_flush(rb, b); /* stored into for real */
    const RegionReg* v = &rb->st[a];
    const bool number = (v->type == RT_INT || v->type == RT_FLOAT || v->type == RT_BOOL) &&
                        region_value(v) != JIT_INVALID_VALUE;
    unsigned value_reg = a;
    if(!number) {
        value_reg = region_source(rb, a);
        if(value_reg >= nregs) value_reg = a; /* a global: copied from its register */
        region_flush(rb, value_reg);
    }
    const JitValueId index = region_int(rb, c, pc);
    const unsigned container = region_source(rb, b);
    region_flush(rb, container);
    JitBuilder* builder = rb->builder;
    const JitStateId state = region_state(rb, rb->st, pc);
    JitImmediate type = {.u32 = (uint32_t)tp_list};
    type.u32 |= region_list_storage(rb->code, rb->source, pc, b);
    if(rb->no_python) {
        rb->entry_version = true;
        type.u32 |= TINYJIT_ITEM_VERSION_CHECKED;
        if(region_entry_item(rb, container, tp_list)) type.u32 |= TINYJIT_ITEM_TYPE_CHECKED;
    }
    const uint32_t list_reg = region_operand_reg(rb, container);
    const JitValueId addr = region_item_addr_split(rb, index, JIT_INVALID_VALUE, type, list_reg, state);
    JitValueId operands[2] = {addr, JIT_INVALID_VALUE};
    JitImmediate kind = {.u32 = 0x100u};
    if(number) {
        operands[1] = region_value(v);
        kind.u32 = v->type == RT_INT ? 0u : v->type == RT_BOOL ? 1u : 2u;
    }
    kind.u32 |= type.u32 & TINYJIT_ITEM_STORAGE_MASK;
    const JitInstId store = jit_builder_emit(builder, JIT_OP_ITEM_STORE, jit_type_unknown(JIT_TYPE_VOID), operands,
                                             number ? 2u : 1u, kind, list_reg | (number ? 0u : value_reg << 16));
    jit_region_inst(rb->region, store)->resume_state = state;
    return true;
}

static uint8_t region_value_type(RegionBuild* rb, JitValueId value) {
    const JitType repr = jit_region_value(rb->region, value)->type.representation;
    return repr == JIT_TYPE_F64 ? RT_FLOAT : repr == JIT_TYPE_BOOL ? RT_BOOL : repr == JIT_TYPE_I64 ? RT_INT : RT_NONE;
}

/*
 * An instance of `type` from numeric arguments that the region keeps virtual:
 * its fields as __init__'s construction plan leaves them (arguments or numeric
 * constants). Running __init__ is replaced by the plan as long as no class
 * changed (type_version, checked here; the class itself is checked on entry).
 */
static bool region_construct_virtual(RegionBuild* rb, py_Type type, unsigned argc, unsigned dst,
                                     const JitValueId* values, int pc) {
    py_TypeInfo* ti = tinypy_typeinfo(type);
    if(rb->vrec_count == TINYJIT_REGION_MAX_VIRTUALS || ti->cached_init.type != tp_function) return false;
    const Function* init = py_touserdata(&ti->cached_init);
    const RegCode* rc = init->decl->regcode;
    if(rc == NULL || rc->jit_code == NULL) return false;
    const JitEaVirtual* cplan = ((const TinyJitCode*)rc->jit_code)->constructor;
    if(cplan == NULL || cplan->type != type) return false;
    RegionVirtual v;
    for(int i = 0; i < cplan->field_count && i < TINYJIT_VIRTUAL_FIELDS; i++) {
        const JitEaField* field = &cplan->fields[i];
        if(field->component >= 0) {
            if((unsigned)field->component >= argc || values[field->component] == JIT_INVALID_VALUE) return false;
            v.field[i] = values[field->component];
            v.ftype[i] = region_value_type(rb, v.field[i]);
            if(v.ftype[i] == RT_NONE) return false;
        } else if(field->constant.type == tp_int) {
            v.field[i] = jit_builder_const_i64(rb->builder, field->constant._i64);
            v.ftype[i] = RT_INT;
        } else if(field->constant.type == tp_float) {
            v.field[i] = jit_builder_const_f64(rb->builder, field->constant._f64);
            v.ftype[i] = RT_FLOAT;
        } else {
            return false;
        }
    }
    const int plan = region_vplan(rb, type, cplan);
    if(plan < 0) return false;
    v.plan = (uint8_t)plan;
    region_load(rb, 0, TINYJIT_VERSION_CHECK, RT_INT, region_state(rb, rb->st, pc));
    v.fresh = JIT_INVALID_VALUE;
    v.home = -1;
    v.opaque = false;
    const int rec = rb->vrec_count++;
    rb->vrec[rec] = v;
    region_write(rb, dst, (JitValueId)rec, RT_VOBJ);
    rb->virtuals_made++;
    return true;
}

/* Build an instance of `type` into register `dst` from `argc` arguments: a
 * numeric value each, or (JIT_INVALID_VALUE) the register copy[i]. */
static bool region_construct(RegionBuild* rb, py_Type type, unsigned argc, unsigned dst, const JitValueId* values,
                             const unsigned* copy, int pc) {
    if(region_construct_virtual(rb, type, argc, dst, values, pc)) return true;
    TinyRegionData* data = &rb->data;
    if(data->construct_count == TINYJIT_REGION_MAX_CONSTRUCTS || argc > TINYJIT_REGION_MAX_ARGS) return false;
    TinyRegionConstruct* plan = &data->constructs[data->construct_count];
    *plan = (TinyRegionConstruct){type, (uint8_t)argc, (uint8_t)dst, {0}};
    JitValueId operands[TINYJIT_REGION_MAX_ARGS];
    uint32_t count = 0;
    for(unsigned i = 0; i < argc; i++) {
        if(values[i] != JIT_INVALID_VALUE) {
            plan->copy[i] = 0xFF;
            operands[count++] = values[i];
        } else {
            plan->copy[i] = (uint8_t)copy[i];
            region_flush(rb, copy[i]);
        }
    }
    /* The instance overwrites it: whatever it names is settled first. */
    region_unshare(rb, dst);
    region_retire(rb, dst);
    JitImmediate imm = {.u32 = data->construct_count++};
    const JitInstId inst = jit_builder_emit(rb->builder, JIT_OP_CONSTRUCT, jit_type_unknown(JIT_TYPE_VOID), operands,
                                            count, imm, dst);
    jit_region_inst(rb->region, inst)->resume_state = region_state(rb, rb->st, pc);
    data->allocates = true;
    region_forget(rb, dst); /* the instance is in memory */
    return true;
}

typedef struct CalleeVal {
    uint8_t kind, type;   /* CV_*; CV_NUM: RT type */
    uint8_t param;        /* CV_PARAM: its index */
    JitValueId value;     /* CV_NUM (build) */
} CalleeVal;

/* A callee value as a number of RT type `want` (an int may become F64). */
static bool callee_number(RegionBuild* rb, RegionCallPlan* plan, CalleeVal* v, uint8_t want, int pc,
                          JitValueId* out) {
    if(v->kind == CV_PARAM) {
        const unsigned i = v->param;
        if(rb == NULL) {
            if(plan->param_kind[i] == CV_UNDEF) {
                plan->param_kind[i] = CV_NUM;
                plan->param_type[i] = want;
            } else if(plan->param_kind[i] != CV_NUM ||
                      !(plan->param_type[i] == want || (plan->param_type[i] == RT_INT && want == RT_FLOAT))) {
                return false;
            }
            v->kind = CV_NUM;
            v->type = plan->param_type[i];
        } else {
            const unsigned reg = plan->param_reg[i];
            const uint8_t type = plan->param_type[i];
            v->value = type == RT_INT ? region_int(rb, reg, pc) : region_exact_float(rb, reg, pc);
            v->kind = CV_NUM;
            v->type = type;
        }
    }
    if(v->kind != CV_NUM) return false;
    if(v->type == want) {
        if(out != NULL) *out = v->value;
        return true;
    }
    if(v->type != RT_INT || want != RT_FLOAT) return false;
    if(rb != NULL && out != NULL) {
        JitImmediate zero = {0};
        *out = jit_builder_emit_value(rb->builder, JIT_OP_I64_TO_F64, region_type(RT_FLOAT), &v->value, 1, zero, 0);
    }
    return true;
}

/* A callee value as an object: the caller register holding it, or UINT32_MAX. */
static unsigned callee_object(RegionBuild* rb, RegionCallPlan* plan, const CalleeVal* v) {
    if(v->kind != CV_PARAM) return UINT32_MAX;
    const unsigned i = v->param;
    if(rb == NULL) {
        if(plan->param_kind[i] == CV_UNDEF) plan->param_kind[i] = CV_REF;
        else if(plan->param_kind[i] != CV_REF) return UINT32_MAX;
    }
    return plan->param_reg[i];
}

/*
 * The callee body on abstract values (see RegionCallPlan): with rb == NULL it
 * only checks it and records the decisions (operation modes, parameter and
 * field types, the class it constructs); otherwise it builds it into the
 * region at caller PC `pc`, inside the call's window, following the same path.
 */
/* What one path through a callee returns (CV_* as RegionCallPlan::result). */
typedef struct CalleeResult {
    uint8_t result, type;
    JitValueId value;
    unsigned reg;
    int target[2]; /* CV_BRANCH: when true, when false; CV_GOTO: target[0] */
} CalleeResult;

/* Branches nested inside an inlined callee (paths that never join double the code walked). */
#define TINYJIT_CALLEE_FORKS 3
/* CalleeResult::result of a walk that reached its stop PC (a join). */
#define CV_JOIN 0xFE
/* With plan->cfg, a walk ends at its block's branch (res->value the
 * condition) or jump; callee_dag goes on. */
#define CV_BRANCH 0xFD
#define CV_GOTO 0xFC

static bool callee_walk(RegionBuild* rb, RegionCallPlan* plan, CalleeVal* v, int start, int depth, int pc,
                        int stop, CalleeResult* res);

/* Mark the callee PCs reachable from `start` before `stop` (forward edges
 * only); false on a backward edge. *returns: a return is among them. */
static bool callee_reach(const RegCode* code, int start, int stop, uint8_t* seen, bool* returns) {
    int stack[TINYJIT_REGION_CALLEE_CODE];
    int depth = 0;
    stack[depth++] = start;
    while(depth > 0) {
        int p = stack[--depth];
        while(p >= 0 && p < code->code.length && p != stop && !seen[p]) {
            seen[p] = 1;
            const RegOpcode op = RBC_OP(c11__getitem(RegBytecode, &code->code, p));
            if(op == RBC_RETURN || op == RBC_RETURN_NONE) {
                *returns = true;
                break;
            }
            int targets[2];
            const int count = branch_targets(code, p, targets);
            for(int i = 0; i < count; i++) {
                if(targets[i] <= p) return false;
                if(depth < TINYJIT_REGION_CALLEE_CODE) stack[depth++] = targets[i];
            }
            if(op == RBC_JUMP || op == RBC_CMP_BRANCH || op == RBC_CMP_I8_BRANCH) break;
            p += 1;
        }
    }
    return true;
}

/* Where the two successors of a branch meet again, with no return before
 * on either side: the first PC reachable from both; -1 if none. */
static int callee_join(const RegCode* code, int a, int b) {
    uint8_t ra[TINYJIT_REGION_CALLEE_CODE] = {0}, rb[TINYJIT_REGION_CALLEE_CODE] = {0};
    bool ret_a = false, ret_b = false;
    if(!callee_reach(code, a, -1, ra, &ret_a) || !callee_reach(code, b, -1, rb, &ret_b)) return -1;
    int join = -1;
    for(int p = 0; p < code->code.length && join < 0; p++)
        if(ra[p] && rb[p]) join = p;
    if(join < 0) return -1;
    uint8_t sa[TINYJIT_REGION_CALLEE_CODE] = {0}, sb[TINYJIT_REGION_CALLEE_CODE] = {0};
    ret_a = ret_b = false;
    if(!callee_reach(code, a, join, sa, &ret_a) || !callee_reach(code, b, join, sb, &ret_b) || ret_a || ret_b)
        return -1;
    return join;
}

/*
 * A conditional branch at callee PC `p`: both successors are walked to their
 * returns on copies of the values, and the results are selected by the
 * condition (if-conversion: everything on both paths is computed, so only
 * arithmetic may follow; a guard failing on the path not taken just resumes
 * the interpreter at the window's start, which redoes the call).
 */
/* Branches of callee `code` run as blocks when an arm does more than
 * arithmetic: reads or writes list items, or reads a field after a branch. */
static bool callee_needs_blocks(const RegCode* code) {
    int first_branch = -1;
    for(int p = 0; p < code->code.length; p++) {
        const RegOpcode op = RBC_OP(c11__getitem(RegBytecode, &code->code, p));
        int targets[2];
        if(op == RBC_STORE_SUBSCR || is_load_subscr(op)) return true;
        if(first_branch >= 0 && is_load_attr(op)) return true;
        if(first_branch < 0 && branch_targets(code, p, targets) != 0) first_branch = p;
    }
    return false;
}

/* Instructions that cannot leave: all a path may run after a heap write. */
static bool callee_quiet_op(RegOpcode op) {
    return op == RBC_NOP || op == RBC_MOVE || op == RBC_LOAD_I16 || op == RBC_LOAD_CONST || op == RBC_LOAD_NIL ||
           op == RBC_JUMP || op == RBC_RETURN_NONE || op == RBC_RETURN;
}

/* The value callee parameter `i` holds now in the frame running the
 * compiled loop (evidence for what the interpreter does not profile). */
static py_TValue* callee_param_value(const RegionCallPlan* plan, int i) {
    if(plan->caller == NULL || i < 0 || i >= plan->nparams) return NULL;
    const int at = plan->kind == CALL_METHOD && i == 0 ? plan->start : plan->call;
    unsigned local;
    int name;
    if(!subscript_origin(plan->caller, at, plan->param_reg[i], &local, &name)) return NULL;
    return frame_origin_value(plan->caller_source, local, name);
}

/* The RT type all of a list's items have (a sample), or RT_NONE. */
static uint8_t list_item_type(py_TValue* list) {
    const int n = py_list_len(list);
    if(n <= 0) return RT_NONE;
    const int stride = n > 64 ? n / 64 : 1;
    py_Type type = 0;
    for(int i = 0; i < n; i += stride) {
        py_TValue value;
        tinypy_list_read(list, i, &value);
        const py_Type t = value.type;
        if(type == 0) type = t;
        else if(t != type) return RT_NONE;
    }
    return type == tp_bool ? RT_BOOL : type == tp_int ? RT_INT : type == tp_float ? RT_FLOAT : RT_NONE;
}

static bool inline_shape_slot_valid(py_Type type, uintptr_t shape, py_Name name, int slot);

/*
 * The attribute `name` of callee parameter `param` as the instance slot the
 * frame's object holds it in now, for a site that never ran (its cache is
 * empty: the callee was compiled before that side of a branch was taken).
 * The region checks the class and shape as for a profiled site. *value: the
 * slot's value.
 */
static bool callee_frame_field(const RegionCallPlan* plan, int param, py_Name name, TinyRegionField* field,
                               py_TValue** value) {
    py_TValue* object = callee_param_value(plan, param);
    if(object == NULL || !object->is_ptr || object->_obj->slots != TINYPY_OBJ_SHAPED_SLOTS) return false;
    ShapeStorage* storage = ShapeObject__storage(object->_obj);
    if(storage == NULL) return false;
    const Shape* shape = ShapeStorage__shape(storage);
    const int slot = Shape__lookup(shape, name);
    if(slot < 0 || slot > UINT16_MAX || !inline_shape_slot_valid(object->type, (uintptr_t)shape, name, slot))
        return false;
    py_TValue* slot_value = ShapeStorage__slot(storage, (uint16_t)slot);
    if(py_isnil(slot_value)) return false;
    *field = (TinyRegionField){object->type, (uint16_t)slot, (Shape*)shape, tinypy_current_vm->type_version};
    *value = slot_value;
    return true;
}

/* Whether the callee site at `pc` never ran (no type feedback at all). */
static bool callee_unprofiled(const RegCode* code, int pc) {
    const RegProfileSite* site = RegProfile__site(code, pc);
    return site == NULL || site->types.first_count == 0;
}

/* A field holding a list, as its object pointer: LOAD_FIELD of type list
 * (the instance's class and shape checked once per entry when they can be). */
static JitValueId region_load_list_field(RegionBuild* rb, unsigned reg, int field, int pc) {
    reg = region_source(rb, reg);
    region_flush(rb, reg);
    const unsigned nregs = (unsigned)rb->code->nregs;
    JitImmediate imm = {.u64 = (uint64_t)(uint32_t)field | ((uint64_t)(uint16_t)tp_list << 32) |
                               (region_entry_object(rb, reg, field) ? TINYJIT_FIELD_CHECKED : 0)};
    const JitValueId value = jit_builder_emit_value(rb->builder, JIT_OP_LOAD_FIELD, region_type(RT_INT), NULL, 0, imm,
                                                    region_is_global(rb, reg) ? 0x100u | (reg - nregs) : reg);
    region_def(rb, value)->resume_state = region_state(rb, rb->st, pc);
    return value;
}

/*
 * ITEM_ADDR in three parts: the container's checks and items pointer
 * (ITEM_DATA), its length (ITEM_LENGTH) and the bounds-checked address over
 * them. In a loop that leaves the container alone the first two are
 * invariant: LICM hoists them, load forwarding merges repeats.
 */
static JitValueId region_item_addr_split(RegionBuild* rb, JitValueId index, JitValueId object, JitImmediate type,
                                         uint32_t reg, JitStateId state) {
    JitBuilder* builder = rb->builder;
    const bool pointer = (type.u32 & TINYJIT_ITEM_POINTER) != 0;
    const JitValueId data = jit_builder_emit_value(builder, JIT_OP_ITEM_DATA, region_type(RT_INT),
                                                   pointer ? &object : NULL, pointer ? 1u : 0u, type, reg);
    region_def(rb, data)->resume_state = state;
    const JitValueId length_operands[2] = {data, object};
    const JitValueId length = jit_builder_emit_value(builder, JIT_OP_ITEM_LENGTH, region_type(RT_INT),
                                                     length_operands, pointer ? 2u : 1u, type, reg);
    JitImmediate split = type;
    split.u32 |= TINYJIT_ITEM_SPLIT;
    const JitValueId operands[3] = {index, data, length};
    const JitValueId addr = jit_builder_emit_value(builder, JIT_OP_ITEM_ADDR, region_type(RT_INT), operands, 3, split, reg);
    region_def(rb, addr)->resume_state = state;
    return addr;
}

/* The address of item `index` of the list whose object pointer is `list`. */
static JitValueId region_list_item_addr(RegionBuild* rb,
                                        JitValueId list,
                                        JitValueId index,
                                        bool store,
                                        int pc,
                                        uint32_t storage) {
    if(!region_seq_access(rb, tp_list, store, pc)) return JIT_INVALID_VALUE;
    JitImmediate type = {.u32 = (uint32_t)tp_list | TINYJIT_ITEM_POINTER | TINYJIT_ITEM_TYPE_CHECKED};
    type.u32 |= storage;
    if(rb->no_python) type.u32 |= TINYJIT_ITEM_VERSION_CHECKED;
    return region_item_addr_split(rb, index, list, type, 0, region_state(rb, rb->st, pc));
}

static bool callee_fork(RegionBuild* rb, RegionCallPlan* plan, CalleeVal* v, int p, int depth, int pc, int stop,
                        CalleeResult* res) {
    const RegCode* code = plan->callee;
    const RegBytecode word = c11__getitem(RegBytecode, &code->code, p);
    const RegOpcode op = RBC_OP(word);
    const unsigned a = RBC_A(word), b = RBC_B(word), c = RBC_C(word);
    if(depth >= TINYJIT_CALLEE_FORKS) return false;
    JitBuilder* builder = rb != NULL ? rb->builder : NULL;
    JitValueId cond = JIT_INVALID_VALUE;
    int when_true, when_false;
    if(op == RBC_CMP_BRANCH || op == RBC_CMP_I8_BRANCH) {
        if(p + 1 >= code->code.length) return false;
        const RegBytecode ext = c11__getitem(RegBytecode, &code->code, p + 1);
        const RegOpcode cmp = compare_from_code(c);
        py_Type types[2];
        const bool imm = op == RBC_CMP_I8_BRANCH;
        if(cmp == RBC_NOP || a >= code->nregs || (!imm && b >= code->nregs)) return false;
        if(!region_compare_types(code, p, types)) {
            /* Never profiled (the callee was compiled before this side ran):
             * the operands' known types, else int; a wrong guess is a guard. */
            const CalleeVal* operand[2] = {&v[a], imm ? NULL : &v[b]};
            for(int i = 0; i < 2; i++) {
                const CalleeVal* x = operand[i];
                /* (The values evolve alike when checking and building: same choice.) */
                const uint8_t t = x != NULL && x->kind == CV_NUM ? x->type : RT_INT;
                if(t != RT_INT && t != RT_FLOAT) return false;
                types[i] = t == RT_FLOAT ? tp_float : tp_int;
            }
        }
        const bool floating = !(types[0] == tp_int && types[1] == tp_int);
        const uint8_t want = floating ? RT_FLOAT : RT_INT;
        JitValueId inputs[2] = {JIT_INVALID_VALUE, JIT_INVALID_VALUE};
        if(!callee_number(rb, plan, &v[a], floating && types[0] == tp_int ? RT_INT : want, pc, &inputs[0]) ||
           !callee_number(rb, plan, &v[a], want, pc, &inputs[0]))
            return false;
        if(imm) {
            if(builder != NULL)
                inputs[1] = floating ? jit_builder_const_f64(builder, (double)(int8_t)b)
                                     : jit_builder_const_i64(builder, (int8_t)b);
        } else if(!callee_number(rb, plan, &v[b], floating && types[1] == tp_int ? RT_INT : want, pc, &inputs[1]) ||
                  !callee_number(rb, plan, &v[b], want, pc, &inputs[1])) {
            return false;
        }
        if(builder != NULL) {
            JitImmediate zero = {0};
            cond = jit_builder_emit_value(builder, numeric_mir_opcode(cmp, floating), region_type(RT_BOOL), inputs, 2,
                                          zero, 0);
        }
        const bool on_true = (c & REG_CMP_BRANCH_TRUE) != 0;
        const int target = p + 1 + RBC_SBX(ext), other = p + 2 + RBC_A(ext);
        when_true = on_true ? target : other;
        when_false = on_true ? other : target;
    } else if(op == RBC_JUMP_IF_TRUE || op == RBC_JUMP_IF_FALSE) {
        if(a >= code->nregs || v[a].kind != CV_NUM || (v[a].type != RT_BOOL && v[a].type != RT_INT)) return false;
        if(builder != NULL) {
            cond = v[a].value;
            if(v[a].type == RT_INT) {
                JitImmediate zero = {0};
                const JitValueId inputs[2] = {cond, jit_builder_const_i64(builder, 0)};
                cond = jit_builder_emit_value(builder, JIT_OP_NE_I64, region_type(RT_BOOL), inputs, 2, zero, 0);
            }
        }
        const int target = p + RBC_SBX(word);
        when_true = op == RBC_JUMP_IF_TRUE ? target : p + 1;
        when_false = op == RBC_JUMP_IF_TRUE ? p + 1 : target;
    } else {
        return false;
    }
    if(when_true <= p || when_false <= p || when_true >= code->code.length || when_false >= code->code.length)
        return false; /* forward only: no loops */
    if(plan->cfg) {
        res->result = CV_BRANCH;
        res->value = cond;
        res->target[0] = when_true;
        res->target[1] = when_false;
        return true;
    }
    CalleeVal other[CALLEE_VALS];
    memcpy(other, v, sizeof(other));
    CalleeResult yes, no;
    const int join = callee_join(code, when_true, when_false);
    if(join >= 0 && (stop < 0 || join <= stop)) {
        /* A diamond: both sides up to the join, their values selected there,
         * then the code after it once (it runs on every path again). */
        if(!callee_walk(rb, plan, v, when_true, depth + 1, pc, join, &yes) ||
           !callee_walk(rb, plan, other, when_false, depth + 1, pc, join, &no) || yes.result != CV_JOIN ||
           no.result != CV_JOIN)
            return false;
        for(int i = 0; i < code->nregs; i++) {
            CalleeVal* x = &v[i];
            const CalleeVal* y = &other[i];
            if(x->kind == y->kind && x->type == y->type && x->param == y->param && x->value == y->value) continue;
            if(x->kind == CV_NUM && y->kind == CV_NUM && x->type == y->type) {
                if(builder != NULL) {
                    JitImmediate zero = {0};
                    const JitValueId inputs[3] = {cond, x->value, y->value};
                    x->value = jit_builder_emit_value(builder, JIT_OP_SELECT, region_type(x->type), inputs, 3, zero, 0);
                }
                continue;
            }
            /* A parameter one side read as a number: still the parameter. */
            if(x->kind == CV_PARAM && y->kind == CV_NUM) continue;
            if(x->kind == CV_NUM && y->kind == CV_PARAM) {
                *x = *y;
                continue;
            }
            *x = (CalleeVal){CV_UNDEF, 0, 0, JIT_INVALID_VALUE}; /* unusable after the join */
        }
        return callee_walk(rb, plan, v, join, depth, pc, stop, res);
    }
    if(!callee_walk(rb, plan, v, when_true, depth + 1, pc, stop, &yes) ||
       !callee_walk(rb, plan, other, when_false, depth + 1, pc, stop, &no) || yes.result != no.result)
        return false;
    if(yes.result == CV_JOIN) {
        /* Both reached the outer join on their own: not merged here. */
        return false;
    }
    *res = yes;
    if(yes.result == CV_UNDEF) return true;
    if(yes.result != CV_NUM || yes.type != no.type || (yes.type != RT_INT && yes.type != RT_FLOAT)) return false;
    if(builder != NULL) {
        JitImmediate zero = {0};
        const JitValueId inputs[3] = {cond, yes.value, no.value};
        res->value = jit_builder_emit_value(builder, JIT_OP_SELECT, region_type(yes.type), inputs, 3, zero, 0);
    }
    return true;
}

/* An incoming edge of a callee block (callee_dag): its MIR block and values. */
typedef struct CalleeEdge {
    JitBlockId from;
    CalleeVal v[CALLEE_VALS];
} CalleeEdge;

/* The RT type a callee value has as a number: a CV_NUM's, or a parameter's
 * that some earlier path read as one (callee_dag converts those on entry when
 * building, so the build only ever sees CV_NUM there); else RT_NONE. */
static uint8_t callee_number_type(const RegionCallPlan* plan, const CalleeVal* x) {
    if(x->kind == CV_NUM) return x->type;
    if(x->kind == CV_PARAM && plan->param_kind[x->param] == CV_NUM) return plan->param_type[x->param];
    return RT_NONE;
}

/* The values edges bring into a block: equal ones kept, numbers of one type
 * (or list pointers of one field) that differ meet in a phi of the block;
 * anything else is unusable there. */
static void callee_merge(RegionBuild* rb, const RegionCallPlan* plan, JitBlockId block, const CalleeEdge* in, int n,
                         CalleeVal* out) {
    memcpy(out, in[0].v, sizeof(CalleeVal) * CALLEE_VALS);
    for(int k = 1; k < n; k++) out[CALLEE_WROTE].kind |= in[k].v[CALLEE_WROTE].kind;
    for(int i = 0; i < plan->callee->nregs; i++) {
        const uint8_t type = callee_number_type(plan, &in[0].v[i]);
        bool same = true, numbers = type != RT_NONE, lists = true;
        for(int k = 0; k < n; k++) {
            const CalleeVal* x = &in[k].v[i];
            same &= x->kind == out[i].kind && x->type == out[i].type && x->param == out[i].param && x->value == out[i].value;
            numbers &= callee_number_type(plan, x) == type;
            lists &= x->kind == CV_LIST && x->param == in[0].v[i].param;
        }
        if(same) continue;
        if(numbers && rb == NULL) {
            out[i] = (CalleeVal){CV_NUM, type, 0, JIT_INVALID_VALUE};
            continue;
        }
        if(numbers || lists) {
            if(rb != NULL) {
                JitValueId inputs[TINYJIT_CALLEE_PREDS];
                for(int k = 0; k < n; k++) inputs[k] = in[k].v[i].value;
                JitImmediate zero = {0};
                const JitInstId phi = jit_builder_emit(rb->builder, JIT_OP_PHI, region_type(lists ? RT_INT : type),
                                                       inputs, (uint32_t)n, zero, 0);
                CalleePhi record = {phi, block, n, {0}, {0}};
                for(int k = 0; k < n; k++) {
                    record.from[k] = in[k].from;
                    record.value[k] = in[k].v[i].value;
                }
                FrontendArena__push(CalleePhi, rb->arena, &rb->callee_phis, record);
                out[i] = lists ? (CalleeVal){CV_LIST, RT_INT, in[0].v[i].param, JIT_INVALID_VALUE}
                               : (CalleeVal){CV_NUM, type, 0, JIT_INVALID_VALUE};
                out[i].value = jit_region_inst(rb->region, phi)->result;
            }
            continue;
        }
        out[i] = (CalleeVal){CV_UNDEF, 0, 0, JIT_INVALID_VALUE};
    }
}

/*
 * A callee with real control flow (plan->cfg): its forward-only code as a
 * DAG of blocks, built in PC order (a topological order). Each block starts
 * from what its incoming edges bring (callee_merge), runs to its branch,
 * jump or return (callee_walk), and hands its values to its successors;
 * returns meet in one block where the caller goes on. The caller's register
 * states are those after the entry block in every other block (what one of
 * those loaded or flushed is its own) and after the callee.
 */
static bool callee_dag(RegionBuild* rb, RegionCallPlan* plan, CalleeVal* entry, int pc, CalleeResult* res) {
    const RegCode* code = plan->callee;
    const int n = code->code.length;
    if(n <= 0 || n > TINYJIT_REGION_CALLEE_CODE) return false;
    bool leader[TINYJIT_REGION_CALLEE_CODE + 1] = {false};
    leader[0] = true;
    for(int p = 0; p < n;) {
        const int width = instruction_width(code, p);
        const RegOpcode op = RBC_OP(c11__getitem(RegBytecode, &code->code, p));
        int targets[2];
        const int count = branch_targets(code, p, targets);
        for(int i = 0; i < count; i++) {
            if(targets[i] <= p || targets[i] >= n) return false;
            leader[targets[i]] = true;
        }
        if((count > 0 || op == RBC_RETURN || op == RBC_RETURN_NONE) && p + width <= n) leader[p + width] = true;
        p += width;
    }
    CalleeEdge* in = calloc((size_t)n * TINYJIT_CALLEE_PREDS, sizeof(CalleeEdge));
    int* nin = calloc((size_t)n, sizeof(int));
    JitBlockId* mir = calloc((size_t)n, sizeof(JitBlockId));
    RegionReg* saved = rb != NULL ? FrontendArena__alloc(&rb->scratch, sizeof(RegionReg) * rb->nstate) : NULL;
    JitBlockId ret_from[TINYJIT_CALLEE_PREDS];
    CalleeResult ret[TINYJIT_CALLEE_PREDS];
    int nret = 0;
    bool ok = in != NULL && nin != NULL && mir != NULL && (rb == NULL || saved != NULL);
    JitBuilder* builder = rb != NULL ? rb->builder : NULL;
    const uint32_t frequency = rb != NULL ? region_frequency(rb, rb->cur_block) : 0;
    if(ok && rb != NULL) memcpy(saved, rb->st, sizeof(RegionReg) * rb->nstate);
    for(int b = 0; ok && b < n; b++) mir[b] = JIT_INVALID_BLOCK;
    /* The MIR blocks in PC order (the source's layout, which lets compare
     * chains fuse): those the plan reached. */
    if(rb == NULL) plan->reached = 1;
    for(int b = 1; ok && builder != NULL && b < n; b++)
        if(leader[b] && (plan->reached >> b & 1u)) mir[b] = region_new_block(rb, rb->cur_block, frequency);
#define CALLEE_EDGE(target, tail, values)                                                                  \
    do {                                                                                                   \
        const int _t = (target);                                                                           \
        if(_t < 0 || _t >= n || !leader[_t] || nin[_t] == TINYJIT_CALLEE_PREDS ||                         \
           (builder != NULL && mir[_t] == JIT_INVALID_BLOCK)) {                                            \
            ok = false;                                                                                    \
            break;                                                                                         \
        }                                                                                                  \
        in[_t * TINYJIT_CALLEE_PREDS + nin[_t]].from = (tail);                                             \
        memcpy(in[_t * TINYJIT_CALLEE_PREDS + nin[_t]].v, (values), sizeof(CalleeVal) * CALLEE_VALS);      \
        nin[_t]++;                                                                                         \
        if(rb == NULL) plan->reached |= UINT64_C(1) << _t;                                                 \
    } while(0)
    for(int start = 0; ok && start < n; start++) {
        if(!leader[start] || (start > 0 && nin[start] == 0)) continue; /* not a block, or never reached */
        int end = start + 1;
        while(end < n && !leader[end]) end++;
        CalleeVal state[CALLEE_VALS];
        if(start == 0) {
            memcpy(state, entry, sizeof(state));
            /* The parameters the plan reads as numbers, converted (and checked) once
             * here: every path then carries the same value into the joins. */
            for(int i = 0; rb != NULL && i < plan->nparams; i++)
                if(plan->param_kind[i] == CV_NUM && !callee_number(rb, plan, &state[i], plan->param_type[i], pc, NULL)) {
                    ok = false;
                    break;
                }
            if(!ok) break;
        } else {
            if(builder != NULL) jit_builder_set_block(builder, mir[start]);
            callee_merge(rb, plan, mir[start], &in[start * TINYJIT_CALLEE_PREDS], nin[start], state);
        }
        if(rb != NULL && start > 0) memcpy(rb->st, saved, sizeof(RegionReg) * rb->nstate);
        CalleeResult r;
        if(!callee_walk(rb, plan, state, start, 0, pc, end < n ? end : -1, &r)) {
            ok = false;
            break;
        }
        /* What the entry block read stays known: it dominates the rest. */
        if(rb != NULL && start == 0) memcpy(saved, rb->st, sizeof(RegionReg) * rb->nstate);
        const JitBlockId tail = builder != NULL ? builder->block : 0;
        if(r.result == CV_JOIN || r.result == CV_GOTO) {
            const int target = r.result == CV_JOIN ? end : r.target[0];
            CALLEE_EDGE(target, tail, state);
            if(ok && builder != NULL) jit_builder_jump(builder, mir[target]);
        } else if(r.result == CV_BRANCH) {
            if(r.target[0] == r.target[1]) {
                CALLEE_EDGE(r.target[0], tail, state);
                if(ok && builder != NULL) jit_builder_jump(builder, mir[r.target[0]]);
            } else {
                CALLEE_EDGE(r.target[0], tail, state);
                if(ok) CALLEE_EDGE(r.target[1], tail, state);
                if(ok && builder != NULL) jit_builder_branch(builder, r.value, mir[r.target[0]], mir[r.target[1]]);
            }
        } else {
            if(nret == TINYJIT_CALLEE_PREDS) {
                ok = false;
                break;
            }
            ret_from[nret] = tail;
            ret[nret++] = r;
        }
    }
#undef CALLEE_EDGE
    /* Every path returns the same kind: None, a number of one type, the same object. */
    for(int k = 1; ok && k < nret; k++)
        ok = ret[k].result == ret[0].result && ret[k].type == ret[0].type &&
             (ret[0].result == CV_UNDEF || ret[0].result == CV_NUM ||
              (ret[0].result == CV_REF && ret[k].reg == ret[0].reg));
    if(ok && nret == 0) ok = false;
    if(ok) {
        *res = ret[0];
        if(builder != NULL && nret > 1) {
            const JitBlockId exit = region_new_block(rb, rb->cur_block, frequency);
            for(int k = 0; k < nret; k++) {
                jit_builder_set_block(builder, ret_from[k]);
                jit_builder_jump(builder, exit);
            }
            jit_builder_set_block(builder, exit);
            if(ret[0].result == CV_NUM) {
                JitValueId inputs[TINYJIT_CALLEE_PREDS];
                CalleePhi record = {0, exit, nret, {0}, {0}};
                for(int k = 0; k < nret; k++) {
                    inputs[k] = ret[k].value;
                    record.from[k] = ret_from[k];
                    record.value[k] = ret[k].value;
                }
                JitImmediate zero = {0};
                record.inst = jit_builder_emit(builder, JIT_OP_PHI, region_type(ret[0].type), inputs, (uint32_t)nret,
                                               zero, 0);
                FrontendArena__push(CalleePhi, rb->arena, &rb->callee_phis, record);
                res->value = jit_region_inst(rb->region, record.inst)->result;
            }
        } else if(builder != NULL) {
            jit_builder_set_block(builder, ret_from[0]);
        }
    }
    if(rb != NULL && saved != NULL) {
        memcpy(rb->st, saved, sizeof(RegionReg) * rb->nstate);
        rb->dict_cache.valid = false;
    }
    free(in);
    free(nin);
    free(mir);
    return ok;
}

static bool region_callee(RegionBuild* rb, RegionCallPlan* plan, int pc) {
    const RegCode* code = plan->callee;
    if(code == NULL || code->nregs > TINYJIT_MIR_INLINE_REGS || code->code.length < 1 ||
       code->code.length > TINYJIT_REGION_CALLEE_CODE || plan->nparams > code->nregs)
        return false;
    CalleeVal v[CALLEE_VALS];
    memset(v, 0, sizeof(v));
    for(int i = 0; i < plan->nparams; i++) v[i] = (CalleeVal){CV_PARAM, 0, (uint8_t)i, JIT_INVALID_VALUE};
    if(rb == NULL) {
        plan->field_count = 0;
        plan->class_name = 0;
        plan->klass = 0;
        plan->cfg = callee_needs_blocks(code);
    }
    CalleeResult res;
    if(plan->cfg ? !callee_dag(rb, plan, v, pc, &res)
                 : !callee_walk(rb, plan, v, 0, 0, pc, -1, &res) || res.result == CV_JOIN)
        return false;
    plan->result = res.result;
    plan->result_type = res.type;
    plan->result_value = res.value;
    plan->result_reg = res.reg;
    return true;
}

/* One path through the callee from `start` to a return, or to `stop` (a join;
 * the values are then left in v) (see region_callee). */
static bool callee_walk(RegionBuild* rb, RegionCallPlan* plan, CalleeVal* v, int start, int depth, int pc,
                        int stop, CalleeResult* res) {
    const RegCode* code = plan->callee;
    const FuncDecl* decl = plan->decl;
    JitBuilder* builder = rb != NULL ? rb->builder : NULL;
    *res = (CalleeResult){CV_UNDEF, 0, JIT_INVALID_VALUE, 0, {-1, -1}};
    int built = -1; /* register holding the instance the callee constructed */
    for(int p = start; p < code->code.length; p++) {
        if(p == stop) {
            res->result = CV_JOIN;
            return built < 0;
        }
        const RegBytecode word = c11__getitem(RegBytecode, &code->code, p);
        const RegOpcode op = RBC_OP(word);
        const unsigned a = RBC_A(word), b = RBC_B(word), c = RBC_C(word);
        if(op == RBC_NOP) continue;
        /* After a heap write nothing may leave: the exit would run the call again. */
        if(v[CALLEE_WROTE].kind != 0 && !callee_quiet_op(op)) return false;
        if(op == RBC_RETURN_NONE) {
            res->result = CV_UNDEF;
            return built < 0;
        }
        if(op == RBC_JUMP) {
            const int target = p + RBC_SBX(word);
            if(target <= p || target >= code->code.length || built >= 0) return false; /* forward only */
            if(plan->cfg) {
                res->result = CV_GOTO;
                res->target[0] = target;
                return true;
            }
            p = target - 1;
            continue;
        }
        if(op == RBC_CMP_BRANCH || op == RBC_CMP_I8_BRANCH || op == RBC_JUMP_IF_TRUE || op == RBC_JUMP_IF_FALSE)
            return built < 0 && callee_fork(rb, plan, v, p, depth, pc, stop, res);
        if(a >= code->nregs) return false;
        if(op == RBC_RETURN) {
            CalleeVal* r = &v[a];
            if(built >= 0) {
                if((int)a != built) return false;
                res->result = CV_BUILT;
                return true;
            }
            if(r->kind == CV_NUM) {
                res->result = CV_NUM;
                res->type = r->type;
                res->value = r->value;
                return true;
            }
            const unsigned reg = callee_object(rb, plan, r);
            if(reg == UINT32_MAX) return false;
            res->result = CV_REF;
            res->reg = reg;
            return true;
        }
        if(built >= 0) return false; /* a construction is returned at once */
        /* After a branch both paths run (unless arms are blocks): arithmetic
         * only (no fields, globals or constructions). */
        if(plan->cfg ? is_region_global_load(op) || is_region_call(op)
                     : depth > 0 && (is_load_attr(op) || is_region_global_load(op) || is_region_call(op)))
            return false;
        if(op == RBC_NOT && b < code->nregs && v[b].kind == CV_NUM && v[b].type == RT_BOOL) {
            JitValueId result = JIT_INVALID_VALUE;
            if(builder != NULL) {
                JitImmediate zero = {0};
                result = jit_builder_emit_value(builder, JIT_OP_NOT_BOOL, region_type(RT_BOOL), &v[b].value, 1, zero, 0);
            }
            v[a] = (CalleeVal){CV_NUM, RT_BOOL, 0, result};
            continue;
        }
        if(is_load_subscr(op)) {
            /* An item of a list field (CV_LIST), typed as its sampled items. */
            if(op == RBC_LOAD_SUBSCR_BRANCH || b >= code->nregs || c >= code->nregs || v[b].kind != CV_LIST) return false;
            const uint8_t item = plan->item_type[v[b].param];
            if(item != RT_INT && item != RT_BOOL && item != RT_FLOAT) return false;
            JitValueId index = JIT_INVALID_VALUE, result = JIT_INVALID_VALUE;
            if(!callee_number(rb, plan, &v[c], RT_INT, pc, &index)) return false;
            if(rb != NULL) {
                const JitValueId addr = region_list_item_addr(rb,
                                                              v[b].value,
                                                              index,
                                                              false,
                                                              pc,
                                                              plan->item_storage[v[b].param]);
                if(addr == JIT_INVALID_VALUE) return false;
                JitImmediate expected = {.u32 = item == RT_FLOAT ? (uint32_t)tp_float : item == RT_BOOL ? (uint32_t)tp_bool
                                                                                                      : (uint32_t)tp_int};
                expected.u32 |= plan->item_storage[v[b].param];
                result = jit_builder_emit_value(builder, JIT_OP_ITEM_LOAD, region_type(item), &addr, 1, expected, 0);
                region_def(rb, result)->resume_state = region_state(rb, rb->st, pc);
            }
            v[a] = (CalleeVal){CV_NUM, item, 0, result};
            continue;
        }
        if(op == RBC_STORE_SUBSCR) {
            /* A number into an item of a list field; nothing may leave after it. */
            if(b >= code->nregs || c >= code->nregs || v[b].kind != CV_LIST || v[a].kind != CV_NUM ||
               (v[a].type != RT_INT && v[a].type != RT_BOOL && v[a].type != RT_FLOAT))
                return false;
            JitValueId index = JIT_INVALID_VALUE;
            if(!callee_number(rb, plan, &v[c], RT_INT, pc, &index)) return false;
            if(rb != NULL) {
                const JitValueId addr = region_list_item_addr(rb,
                                                              v[b].value,
                                                              index,
                                                              true,
                                                              pc,
                                                              plan->item_storage[v[b].param]);
                if(addr == JIT_INVALID_VALUE) return false;
                const JitValueId operands[2] = {addr, v[a].value};
                JitImmediate kind = {.u32 = v[a].type == RT_INT ? 0u : v[a].type == RT_BOOL ? 1u : 2u};
                kind.u32 |= plan->item_storage[v[b].param];
                const JitInstId store = jit_builder_emit(builder, JIT_OP_ITEM_STORE, jit_type_unknown(JIT_TYPE_VOID),
                                                         operands, 2, kind, 0);
                jit_region_inst(rb->region, store)->resume_state = region_state(rb, rb->st, pc);
            }
            v[CALLEE_WROTE].kind = 1;
            continue;
        }
        if(op == RBC_LOAD_I16) {
            v[a] = (CalleeVal){CV_NUM, RT_INT, 0, builder != NULL ? jit_builder_const_i64(builder, RBC_SBX(word))
                                                                   : JIT_INVALID_VALUE};
            continue;
        }
        if(op == RBC_LOAD_CONST) {
            if(RBC_BX(word) >= decl->code.consts.length) return false;
            const py_TValue* k = c11__at(py_TValue, &decl->code.consts, RBC_BX(word));
            if(k->type == tp_int)
                v[a] = (CalleeVal){CV_NUM, RT_INT, 0, builder != NULL ? jit_builder_const_i64(builder, k->_i64)
                                                                       : JIT_INVALID_VALUE};
            else if(k->type == tp_float)
                v[a] = (CalleeVal){CV_NUM, RT_FLOAT, 0, builder != NULL ? jit_builder_const_f64(builder, k->_f64)
                                                                         : JIT_INVALID_VALUE};
            else
                return false;
            continue;
        }
        if(op == RBC_MOVE) {
            if(b >= code->nregs) return false;
            v[a] = v[b];
            continue;
        }
        if(op == RBC_LOAD_NIL) {
            v[a] = (CalleeVal){CV_NIL, 0, 0, JIT_INVALID_VALUE};
            continue;
        }
        if(is_region_numeric_op(op) && !is_identity_op(op)) {
            py_Type types[2];
            const bool immediate = is_arith_i8(op) || is_compare_i8(op);
            if(b >= code->nregs || (!immediate && c >= code->nregs)) return false;
            int mode = region_op_mode(code, NULL, p, op, types);
            if(plan->cfg && callee_unprofiled(code, p)) {
                /* Never ran: the operands' known types (else int); a wrong guess is a guard. */
                const CalleeVal* operand[2] = {&v[b], immediate ? NULL : &v[c]};
                for(int i = 0; i < 2; i++) {
                    const CalleeVal* x = operand[i];
                    const uint8_t t = x != NULL && x->kind == CV_NUM ? x->type
                                      : x != NULL && x->kind == CV_PARAM && plan->param_kind[x->param] == CV_NUM
                                          ? plan->param_type[x->param]
                                          : RT_INT;
                    if(t != RT_INT && t != RT_FLOAT) return false;
                    types[i] = t == RT_FLOAT ? tp_float : tp_int;
                }
                const bool f = types[0] == tp_float || types[1] == tp_float;
                mode = numeric_mir_opcode(op, f) != JIT_OP_NOP ? (f ? 1 : 0) : -1;
            }
            if(mode < 0) return false;
            const bool floating = mode == 1;
            const uint8_t want0 = floating ? RT_FLOAT : RT_INT;
            JitValueId inputs[2] = {JIT_INVALID_VALUE, JIT_INVALID_VALUE};
            /* An int operand of an F64 operation is converted after its int check. */
            if(!callee_number(rb, plan, &v[b], floating && types[0] == tp_int ? RT_INT : want0, pc, &inputs[0]) ||
               !callee_number(rb, plan, &v[b], want0, pc, &inputs[0]))
                return false;
            if(immediate) {
                if(builder != NULL)
                    inputs[1] = floating ? jit_builder_const_f64(builder, (double)(int8_t)c)
                                         : jit_builder_const_i64(builder, (int8_t)c);
            } else if(!callee_number(rb, plan, &v[c], floating && types[1] == tp_int ? RT_INT : want0, pc, &inputs[1]) ||
                      !callee_number(rb, plan, &v[c], want0, pc, &inputs[1])) {
                return false;
            }
            const JitOpcode mir_op = numeric_mir_opcode(op, floating);
            const uint8_t type = is_boolean_result(op) ? RT_BOOL : floating ? RT_FLOAT : RT_INT;
            JitValueId result = JIT_INVALID_VALUE;
            if(builder != NULL) {
                const JitStateId state = mir_op_can_exit(mir_op) ? region_state(rb, rb->st, pc) : JIT_INVALID_STATE;
                JitImmediate zero = {0};
                result = jit_builder_emit_value(builder, mir_op, region_type(type), inputs, 2, zero, 0);
                region_def(rb, result)->resume_state = state;
                if(mir_op_can_raise(mir_op)) region_keep(rb, result);
            }
            v[a] = (CalleeVal){CV_NUM, type, 0, result};
            continue;
        }
        if(is_load_attr(op)) {
            const int param = v[a].param;
            const unsigned reg = callee_object(rb, plan, &v[a]);
            if(reg == UINT32_MAX) return false;
            if(rb == NULL) {
                TinyRegionField field;
                py_Type use = region_use_type(code, NULL, p + 1, a);
                if(plan->field_count == TINYJIT_REGION_CALLEE_FIELDS || RBC_B(word) >= (unsigned)decl->code.names.length)
                    return false;
                const py_Name name = c11__getitem(py_Name, &decl->code.names, RBC_B(word));
                /* What the frame's object holds there now: the kind of a value
                 * no use types, and the slot of a site that never ran. */
                py_TValue* value = NULL;
                if(!region_field_site(code, p, &field)) {
                    if(!plan->cfg || !callee_frame_field(plan, param, name, &field, &value)) return false;
                } else if(use == 0) {
                    py_TValue* object = callee_param_value(plan, param);
                    if(object != NULL && object->is_ptr && object->_obj->slots == TINYPY_OBJ_SHAPED_SLOTS)
                        value = py_getdict(object, name);
                }
                if(use == 0 && value != NULL && (value->type == tp_int || value->type == tp_float) &&
                   callee_unprofiled(code, p))
                    use = value->type;
                if(use == 0) {
                    /* Not a number: a list (its items sampled). */
                    if(value == NULL || value->type != tp_list || !plan->cfg) return false;
                    plan->item_type[plan->field_count] = list_item_type(value);
                    plan->item_storage[plan->field_count] = list_storage_flags(value);
                    plan->mode[p] = CALLEE_LIST_FIELD;
                } else {
                    plan->mode[p] = use == tp_float ? RT_FLOAT : RT_INT;
                }
                plan->field_of[p] = (uint8_t)plan->field_count;
                plan->fields[plan->field_count++] = field;
                v[a] = plan->mode[p] == CALLEE_LIST_FIELD ? (CalleeVal){CV_LIST, RT_INT, plan->field_of[p], JIT_INVALID_VALUE}
                                                          : (CalleeVal){CV_NUM, plan->mode[p], 0, JIT_INVALID_VALUE};
            } else {
                const int field = region_field_index(rb, &plan->fields[plan->field_of[p]]);
                if(field < 0) return false;
                if(plan->mode[p] == CALLEE_LIST_FIELD)
                    v[a] = (CalleeVal){CV_LIST, RT_INT, plan->field_of[p], region_load_list_field(rb, reg, field, pc)};
                else
                    v[a] = (CalleeVal){CV_NUM, plan->mode[p], 0, region_load_field(rb, reg, field, plan->mode[p], pc)};
            }
            continue;
        }
        if(is_region_global_load(op)) {
            /* Only the class the body constructs (checked on entry into the region). */
            if(rb == NULL) {
                const RegInlineCache* cache = region_site_cache(code, p);
                if(plan->class_name != 0 || RBC_BX(word) >= decl->code.names.length || cache == NULL ||
                   cache->kind != REG_IC_KIND_GLOBAL || cache->variant != REG_GLOBAL_CACHE_GLOBAL || cache->guard0 == 0)
                    return false;
                NameDict* dict = (NameDict*)cache->guard0;
                const py_Name name = c11__getitem(py_Name, &decl->code.names, RBC_BX(word));
                const int slot = NameDict__find_index(dict, name);
                if(slot < 0 || dict->items[slot].value.type != tp_type) return false;
                plan->class_name = name;
                plan->class_dict = dict;
                plan->klass = py_totype(&dict->items[slot].value);
            }
            v[a] = (CalleeVal){CV_CLASS, 0, 0, JIT_INVALID_VALUE};
            continue;
        }
        if(is_region_call(op)) {
            /* Constructing the class loaded above. */
            const unsigned argc = b;
            if(RBC_C(word) != 0 || v[a].kind != CV_CLASS || a + 2u + argc > (unsigned)code->nregs ||
               v[a + 1].kind != CV_NIL || argc > TINYJIT_REGION_MAX_ARGS)
                return false;
            if(rb == NULL) {
                const RegInlineCache* cache = region_site_cache(code, p);
                if(cache == NULL || cache->kind != REG_IC_KIND_CALL || cache->variant != REG_CALL_CACHE_CONSTRUCT ||
                   cache->argc != argc || cache->type != plan->klass ||
                   cache->version0 != tinypy_current_vm->type_version || cache->guard1 == 0 ||
                   !region_constructible(plan->klass, (FuncDecl*)cache->guard1, argc))
                    return false;
                plan->init = (FuncDecl*)cache->guard1;
            }
            JitValueId values[TINYJIT_REGION_MAX_ARGS];
            unsigned copy[TINYJIT_REGION_MAX_ARGS];
            for(unsigned i = 0; i < argc; i++) {
                CalleeVal* arg = &v[a + 2u + i];
                values[i] = JIT_INVALID_VALUE;
                copy[i] = UINT32_MAX;
                if(arg->kind == CV_NUM) {
                    values[i] = arg->value;
                } else {
                    copy[i] = callee_object(rb, plan, arg);
                    if(copy[i] == UINT32_MAX) return false;
                }
            }
            if(rb != NULL && !region_construct(rb, plan->klass, argc, plan->dst, values, copy, pc)) return false;
            v[a] = (CalleeVal){CV_BUILT, 0, 0, JIT_INVALID_VALUE};
            built = (int)a;
            continue;
        }
        return false;
    }
    return false;
}

/* 0: plain instruction, 1: block terminator, -1: the region must end here. */
static int region_instruction(RegionBuild* rb, RegionBlock* blk, int pc);

/* The start of an inlined call's window: the callable is not materialized (a
 * global function or class was checked on entry into the region); a method is
 * checked here, its receiver staying in R[A] for the interpreter. */
static int region_call_start(RegionBuild* rb, int pc, RegBytecode word) {
    RegionCallPlan plan;
    const int call = rb->call_of[pc - rb->first];
    if(!region_call_plan(rb->code, rb->source, rb->kind, rb->ea, call, &plan) || plan.start != pc) return -1;
    const unsigned a = RBC_A(word);
    jit_builder_set_source(rb->builder, pc, -1);
    const bool method = plan.kind == CALL_METHOD;
    /* The receiver is read where its value is in memory (a copy's source). */
    const unsigned receiver = method ? region_source(rb, a) : a;
    if(method) region_flush(rb, receiver);
    rb->window_start = pc;
    rb->window_call = call;
    if(method) {
        /* A receiver the region never changes is checked once per entry. */
        const bool invariant = rb->no_python &&
                               (receiver < (unsigned)rb->code->temp_base || region_is_global(rb, receiver)) &&
                               !rb->written[receiver] && !rb->st[receiver].pending && rb->st[receiver].type == RT_NONE;
        int known = -1;
        for(int i = 0; i < rb->entry_method_count; i++)
            if(rb->entry_method_pc[i] == pc && rb->entry_method_reg[i] == receiver) known = i;
        if(invariant && known < 0 && rb->entry_method_count < TINYJIT_REGION_ENTRY_METHODS) {
            known = rb->entry_method_count++;
            rb->entry_method_pc[known] = pc;
            rb->entry_method_reg[known] = receiver;
        }
        if(!invariant || known < 0) {
            JitImmediate site = {.u32 = (uint32_t)pc};
            const JitInstId check = jit_builder_emit(rb->builder, JIT_OP_CHECK_METHOD, jit_type_unknown(JIT_TYPE_VOID),
                                                     NULL, 0, site, region_operand_reg(rb, receiver));
            jit_region_inst(rb->region, check)->resume_state = region_state(rb, rb->st, pc);
        }
        region_forget(rb, a + 1u);
    } else {
        region_forget(rb, a);
    }
    return 0;
}

/* After a callee: close the window and give the caller its result. */
static int region_call_result(RegionBuild* rb, const RegionCallPlan* plan, int pc) {
    const unsigned dst = plan->dst;
    rb->window_start = rb->window_call = -1;
    jit_builder_set_source(rb->builder, pc, -1);
    switch(plan->result) {
        case CV_NUM:
            region_write(rb, dst, plan->result_value, plan->result_type);
            if(plan->result_type == RT_BOOL) rb->st[dst].fval = JIT_INVALID_VALUE;
            break;
        case CV_REF:
            /* A parameter object returned: as MOVE copies it (a virtual one by name). */
            if(plan->result_reg != dst && rb->st[plan->result_reg].type == RT_VOBJ) {
                region_alias_virtual(rb, dst, plan->result_reg);
            } else if(plan->result_reg != dst) {
                region_flush(rb, plan->result_reg);
                region_unshare(rb, dst);
                mir_store_register(rb->builder, rb->dummy, dst, 3u, plan->result_reg);
                rb->st[dst] = rb->st[plan->result_reg];
                rb->st[dst].pending = false;
            }
            break;
        case CV_BUILT: break; /* already in memory */
        default:
            /* A None result is not materialized: nothing may read it. */
            if(temp_read_later(rb->code, rb->entry, pc + 1, dst)) return -1;
            region_forget(rb, dst);
            break;
    }
    rb->inlined_calls++;
    return 0;
}

/* CALL closing a window: the callee body on the region's values, or the construction. */
static int region_inline_call(RegionBuild* rb, int pc, RegBytecode word) {
    RegionCallPlan plan;
    if(!region_call_plan(rb->code, rb->source, rb->kind, rb->ea, pc, &plan) || plan.start != rb->window_start)
        return -1;
    if(plan.kind == CALL_CONSTRUCT) {
        const unsigned a = RBC_A(word), argc = RBC_B(word);
        JitValueId values[TINYJIT_REGION_MAX_ARGS];
        unsigned copy[TINYJIT_REGION_MAX_ARGS];
        for(unsigned i = 0; i < argc; i++) {
            const RegionReg* r = &rb->st[a + 2u + i];
            const bool number = (r->type == RT_INT || r->type == RT_FLOAT || r->type == RT_BOOL) &&
                                region_value(r) != JIT_INVALID_VALUE;
            values[i] = number ? region_value(r) : JIT_INVALID_VALUE;
            copy[i] = a + 2u + i;
        }
        if(!region_construct(rb, plan.klass, argc, a, values, copy, pc)) return -1;
        plan.result = CV_BUILT;
        return region_call_result(rb, &plan, pc);
    }
    if(!region_callee(rb, &plan, pc)) return -1;
    return region_call_result(rb, &plan, pc);
}

/* An operator dispatched to a Python dunder: a window of its own, checking the
 * left operand's exact type (which picks the method) and the class versions.
 * A compare-branch then branches on the result (1: block terminator). */
static int region_dunder(RegionBuild* rb, RegionBlock* blk, int pc) {
    RegionCallPlan plan;
    if(!region_call_plan(rb->code, rb->source, rb->kind, rb->ea, pc, &plan) || plan.kind != CALL_DUNDER) return -1;
    jit_builder_set_source(rb->builder, pc, -1);
    /* Virtual operands stay virtual: their class is known. */
    const RegionReg* left = &rb->st[plan.param_reg[0]];
    const bool known = left->type == RT_VOBJ && rb->data.vplans[rb->vrec[left->ival].plan].type == plan.types[0];
    unsigned left_reg = region_source(rb, plan.param_reg[0]);
    if(left_reg >= (unsigned)rb->code->nregs) left_reg = plan.param_reg[0]; /* CHECK_TYPE reads registers */
    if(!known) region_flush(rb, left_reg);
    if(rb->st[plan.param_reg[1]].type != RT_VOBJ && rb->st[plan.param_reg[1]].type != RT_COPY)
        region_flush(rb, plan.param_reg[1]);
    rb->window_start = rb->window_call = pc;
    const JitStateId state = region_state(rb, rb->st, pc);
    if(!known) {
        JitImmediate type = {.u32 = (uint32_t)plan.types[0]};
        const JitInstId check = jit_builder_emit(rb->builder, JIT_OP_CHECK_TYPE, jit_type_unknown(JIT_TYPE_VOID), NULL,
                                                 0, type, left_reg);
        jit_region_inst(rb->region, check)->resume_state = state;
    }
    region_load(rb, 0, TINYJIT_VERSION_CHECK, RT_INT, state);
    if(!region_callee(rb, &plan, pc)) return -1;
    if(plan.dst != UINT32_MAX) return region_call_result(rb, &plan, pc);
    rb->window_start = rb->window_call = -1;
    rb->inlined_calls++;
    const RegBytecode word = c11__getitem(RegBytecode, &rb->code->code, pc);
    const RegBytecode ext = c11__getitem(RegBytecode, &rb->code->code, pc + 1);
    JitValueId cond = plan.result_value;
    if(plan.result_type == RT_INT) {
        /* An int result is tested for truth. */
        JitImmediate zero = {0};
        const JitValueId inputs[2] = {cond, jit_builder_const_i64(rb->builder, 0)};
        cond = jit_builder_emit_value(rb->builder, JIT_OP_NE_I64, region_type(RT_BOOL), inputs, 2, zero, 0);
    }
    const bool on_true = (RBC_C(word) & REG_CMP_BRANCH_TRUE) != 0;
    const int target = pc + 1 + RBC_SBX(ext), other = pc + 2 + RBC_A(ext);
    blk->term = TERM_BRANCH;
    blk->cond = cond;
    blk->succ[0] = on_true ? target : other;
    blk->succ[1] = on_true ? other : target;
    return 1;
}

/*
 * The DictEntry* of key register `key` in the dict in register `container`
 * (0: absent), probing once per block and pair (`key in d` then `d[key]`):
 * nothing changes a dict inside a region that runs no Python.
 */
static JitValueId region_dict_find(RegionBuild* rb, int pc, unsigned container, unsigned key, int kind) {
    if(rb->st[container].type == RT_VOBJ) return JIT_INVALID_VALUE; /* not a dict */
    const unsigned source = region_source(rb, container);
    region_flush(rb, source);
    JitValueId key_value = JIT_INVALID_VALUE;
    uint32_t imm = 0;
    unsigned key_reg = UINT32_MAX;
    if(kind == DICT_KEY_INT) {
        key_value = region_int(rb, key, pc);
    } else {
        key_reg = region_source(rb, key);
        if(key_reg >= (unsigned)rb->code->nregs) key_reg = key; /* the probe reads a register */
        region_flush(rb, key_reg);
        imm = key_reg | 0x10000u;
    }
    if(rb->no_python && rb->dict_cache.valid && rb->dict_cache.container == source &&
       rb->dict_cache.key_value == key_value && rb->dict_cache.key_reg == key_reg)
        return rb->dict_cache.entry;
    /* The builtin dict methods it stands for: checked on entry (or here). */
    if(rb->no_python) rb->entry_version = true;
    else region_load(rb, 0, TINYJIT_VERSION_CHECK, RT_INT, region_state(rb, rb->st, pc));
    JitImmediate how = {.u32 = imm};
    const JitValueId entry = jit_builder_emit_value(rb->builder, JIT_OP_DICT_FIND, region_type(RT_INT), &key_value,
                                                    key_value != JIT_INVALID_VALUE ? 1u : 0u, how,
                                                    region_operand_reg(rb, source));
    region_def(rb, entry)->resume_state = region_state(rb, rb->st, pc);
    rb->dict_cache = (struct RegionDictCache){true, source, key_reg, key_value, entry};
    rb->dict_cache_block = rb->cur_block;
    return entry;
}

/* CONTAINS/NOT_CONTAINS A = R[C] in R[B] on a dict (region_dict_site). */
static bool region_dict_contains(RegionBuild* rb, int pc, RegBytecode word) {
    const unsigned a = RBC_A(word), b = RBC_B(word), c = RBC_C(word), nregs = (unsigned)rb->code->nregs;
    const int kind = region_dict_site(rb->code, pc, true);
    if(a >= nregs || b >= nregs || c >= nregs || kind == DICT_KEY_NONE) return false;
    const JitValueId entry = region_dict_find(rb, pc, b, c, kind);
    if(entry == JIT_INVALID_VALUE) return false;
    JitImmediate zero = {0};
    const JitValueId inputs[2] = {entry, rb->dummy};
    const JitValueId found = jit_builder_emit_value(rb->builder,
                                                    RBC_OP(word) == RBC_NOT_CONTAINS ? JIT_OP_EQ_I64 : JIT_OP_NE_I64,
                                                    region_type(RT_BOOL), inputs, 2, zero, 0);
    region_write(rb, a, found, RT_BOOL);
    return true;
}

/* R[A] = R[B][R[C]] on a dict: the probe's entry, its value as the consumer's
 * number or copied into R[A]; an absent key resumes the interpreter (KeyError). */
static bool region_dict_get(RegionBuild* rb, int pc, RegBytecode word) {
    const unsigned a = RBC_A(word), b = RBC_B(word), c = RBC_C(word);
    const int kind = region_dict_site(rb->code, pc, false);
    if(kind == DICT_KEY_NONE) return false;
    const JitValueId entry = region_dict_find(rb, pc, b, c, kind);
    if(entry == JIT_INVALID_VALUE) return false;
    const JitStateId state = region_state(rb, rb->st, pc);
    const py_Type use = region_use_type(rb->code, rb->kind, pc + 1, a);
    if(use == tp_int || use == tp_float) {
        JitImmediate expected = {.u32 = (uint32_t)use | TINYJIT_ITEM_ENTRY};
        const uint8_t rt = use == tp_float ? RT_FLOAT : RT_INT;
        const JitValueId item = jit_builder_emit_value(rb->builder, JIT_OP_ITEM_LOAD, region_type(rt), &entry, 1,
                                                       expected, 0);
        region_def(rb, item)->resume_state = state;
        region_write(rb, a, item, rt);
        return true;
    }
    region_unshare(rb, a);
    region_retire(rb, a);
    JitImmediate copy = {.u32 = TINYJIT_ITEM_ENTRY};
    const JitInstId load = jit_builder_emit(rb->builder, JIT_OP_ITEM_LOAD, jit_type_unknown(JIT_TYPE_VOID), &entry, 1,
                                            copy, a);
    JitInst* inst = jit_region_inst(rb->region, load);
    inst->effects |= JIT_EFFECT_WRITE_RUNTIME | JIT_EFFECT_BARRIER;
    inst->resume_state = state;
    if(rb->st[a].pending) rb->deferred++;
    rb->st[a] = (RegionReg){JIT_INVALID_VALUE, JIT_INVALID_VALUE, RT_NONE, false, RT_NONE, false};
    return true;
}

/*
 * R[A] = R[B][R[C]] on a list or tuple (region_item_type): the item's address,
 * then the item as its consumer's number (guarded) or copied into R[A]. A
 * failed check resumes the interpreter at the subscript.
 */
/* Is `reg`, an ITEM_ADDR container of `type`, checked on entry (a local or
 * global the region never writes, its type then checked once per entry)? */
static bool region_entry_item(RegionBuild* rb, unsigned reg, py_Type type) {
    if((reg >= (unsigned)rb->code->temp_base && !region_is_global(rb, reg)) || reg >= TINYJIT_REGION_STATE ||
       rb->written[reg] || rb->st[reg].pending || rb->st[reg].type != RT_NONE)
        return false;
    for(int i = 0; i < rb->entry_item_count; i++)
        if(rb->entry_item_reg[i] == reg) return rb->entry_item_type[i] == type;
    if(rb->entry_item_count >= TINYJIT_REGION_ENTRY_METHODS) return false;
    rb->entry_item_reg[rb->entry_item_count] = reg;
    rb->entry_item_type[rb->entry_item_count++] = type;
    return true;
}

static bool region_subscript(RegionBuild* rb, int pc, RegBytecode word) {
    const unsigned a = RBC_A(word), b = RBC_B(word), c = RBC_C(word), nregs = (unsigned)rb->code->nregs;
    if(a >= nregs || b >= nregs || c >= nregs) return false;
    /* A virtual list or tuple at a constant index: the item itself. */
    const TinyVirtualPlan* seq = region_seq_of(rb, &rb->st[b]);
    unsigned item_index;
    if(seq != NULL && region_const_index(rb, c, seq->nfields, &item_index) &&
       region_seq_access(rb, seq->type, false, pc)) {
        const RegionVirtual* v = &rb->vrec[rb->st[b].ival];
        const JitValueId item = v->field[item_index];
        const uint8_t type = v->ftype[item_index];
        region_write(rb, a, item, type);
        return true;
    }
    const py_Type container = region_item_type(rb->code, pc);
    if(container == 0) return region_dict_get(rb, pc, word);
    if(rb->st[b].type == RT_VOBJ) region_flush(rb, b); /* indexed for real */
    const JitValueId index = region_int(rb, c, pc);
    const unsigned source = region_source(rb, b);
    region_flush(rb, source);
    JitBuilder* builder = rb->builder;
    const JitStateId state = region_state(rb, rb->st, pc);
    JitImmediate type = {.u32 = (uint32_t)container};
    if(container == tp_list) type.u32 |= region_list_storage(rb->code, rb->source, pc, b);
    if(rb->no_python) {
        /* No Python code runs between the entry and here: the builtin
         * __getitem__ (type_version) and an unwritten container's type are
         * checked there, once, instead of at every access. */
        rb->entry_version = true;
        type.u32 |= TINYJIT_ITEM_VERSION_CHECKED;
        if(region_entry_item(rb, source, container)) type.u32 |= TINYJIT_ITEM_TYPE_CHECKED;
    }
    const JitValueId addr = region_item_addr_split(rb, index, JIT_INVALID_VALUE, type, region_operand_reg(rb, source), state);
    const py_Type use = region_use_type(rb->code, rb->kind, pc + 1, a);
    if(use == tp_int || use == tp_float) {
        JitImmediate expected = {.u32 = (uint32_t)use};
        expected.u32 |= type.u32 & TINYJIT_ITEM_STORAGE_MASK;
        const uint8_t rt = use == tp_float ? RT_FLOAT : RT_INT;
        const JitValueId item = jit_builder_emit_value(builder, JIT_OP_ITEM_LOAD, region_type(rt), &addr, 1, expected, 0);
        region_def(rb, item)->resume_state = state;
        region_write(rb, a, item, rt);
        return true;
    }
    /* Any other value: into R[A]'s memory. Whatever R[A] named before is
     * settled first (copies of it, a carried object it is the home of). */
    region_unshare(rb, a);
    region_retire(rb, a);
    JitImmediate copy = {.u32 = type.u32 & TINYJIT_ITEM_STORAGE_MASK};
    const JitInstId load = jit_builder_emit(builder, JIT_OP_ITEM_LOAD, jit_type_unknown(JIT_TYPE_VOID), &addr, 1, copy, a);
    jit_region_inst(rb->region, load)->effects |= JIT_EFFECT_WRITE_RUNTIME | JIT_EFFECT_BARRIER;
    if(rb->st[a].pending) rb->deferred++;
    rb->st[a] = (RegionReg){JIT_INVALID_VALUE, JIT_INVALID_VALUE, RT_NONE, false, RT_NONE, false};
    return true;
}

/*
 * UNPACK_SEQUENCE A, B, C in place. A virtual list/tuple's fields are the
 * values themselves. Otherwise UNPACK_CHECK proves the source is exactly the
 * sequence seen while compiling (type, storage, length; the interpreter redoes
 * the unpack otherwise) and yields its items pointer; each field is then
 * loaded as its consumer's number (a raw payload for compact storage) or
 * copied into its register.
 */
static bool region_unpack(RegionBuild* rb, int pc, RegBytecode word) {
    const unsigned a = RBC_A(word), b = RBC_B(word), n = RBC_C(word);
    const TinyVirtualPlan* seq = region_seq_of(rb, &rb->st[b]);
    if(seq != NULL && seq->nfields == n) {
        const RegionVirtual* v = &rb->vrec[rb->st[b].ival];
        for(unsigned i = 0; i < n; i++) region_write(rb, a + i, v->field[i], v->ftype[i]);
        return true;
    }
    uint32_t imm;
    if(!region_unpack_site(rb->code, rb->source, pc, &imm)) return false;
    if(rb->st[b].type == RT_VOBJ) region_flush(rb, b);
    const unsigned source = region_source(rb, b);
    region_flush(rb, source);
    JitBuilder* builder = rb->builder;
    const JitStateId state = region_state(rb, rb->st, pc);
    JitImmediate check = {.u32 = imm};
    const JitValueId items = jit_builder_emit_value(builder, JIT_OP_UNPACK_CHECK, region_type(RT_INT), NULL, 0, check,
                                                    region_operand_reg(rb, source));
    region_def(rb, items)->resume_state = state;
    const uint32_t storage = imm & TINYJIT_ITEM_STORAGE_MASK;
    for(unsigned i = 0; i < n; i++) {
        const JitValueId at[2] = {items, jit_builder_const_i64(builder, (int64_t)i)};
        const py_Type use = region_use_type(rb->code, rb->kind, pc + 1, a + i);
        if(use == tp_int || use == tp_float) {
            JitImmediate expected = {.u32 = (uint32_t)use | storage};
            const uint8_t rt = use == tp_float ? RT_FLOAT : RT_INT;
            const JitValueId item = jit_builder_emit_value(builder, JIT_OP_ITEM_LOAD, region_type(rt), at, 2, expected, 0);
            region_def(rb, item)->resume_state = state;
            region_write(rb, a + i, item, rt);
            continue;
        }
        region_unshare(rb, a + i);
        region_retire(rb, a + i);
        JitImmediate copy = {.u32 = storage};
        const JitInstId load = jit_builder_emit(builder, JIT_OP_ITEM_LOAD, jit_type_unknown(JIT_TYPE_VOID), at, 2, copy, a + i);
        jit_region_inst(rb->region, load)->effects |= JIT_EFFECT_WRITE_RUNTIME | JIT_EFFECT_BARRIER;
        if(rb->st[a + i].pending) rb->deferred++;
        rb->st[a + i] = (RegionReg){JIT_INVALID_VALUE, JIT_INVALID_VALUE, RT_NONE, false, RT_NONE, false};
    }
    return true;
}

/*
 * A range loop heading the region, iterated in registers. Entries (the
 * preheader, side entries into the loop) load the iterator's current, step and
 * stop; nothing is pending there, so a failed check resumes at the entry.
 */
static void region_range_entry(RegionBuild* rb, RegionReg* out) {
    JitBuilder* builder = rb->builder;
    JitValueId field[4];
    /* A range counting up from zero or above in the frame being compiled: the
     * optimizer may then guard the loop's values as non-negative and small. */
    uint32_t hint = 0;
    const py_Frame* frame = tinyjit_compile_frame;
    if(rb->range_kind == RANGE_ITER_RANGE && frame != NULL && frame->co == rb->source && frame->locals != NULL &&
       !frame->is_locals_special && frame->locals[rb->range_reg].type == tp_range_iterator) {
        const RangeIterator* it = py_touserdata(&frame->locals[rb->range_reg]);
        if(it->current >= 0 && it->range.step > 0) hint = JIT_IMM_RANGE_HINT_NONNEG;
    }
    for(uint32_t f = 0; f < 4; f++) {
        if(f == 1) continue; /* the stop only matters through the count */
        /* List/tuple: 0 index, 2 items, 3 length. Dict: 0 entry pointer,
         * 2 key/value offset (unused for items), 3 end pointer. */
        JitImmediate imm = {.u32 = f | ((uint32_t)rb->range_kind << 8) | rb->range_storage | hint};
        field[f] = jit_builder_emit_value(builder, JIT_OP_RANGE_LOAD, region_type(RT_INT), NULL, 0, imm,
                                          (uint32_t)rb->range_reg);
        region_def(rb, field[f])->resume_state = JIT_INVALID_STATE;
    }
    const unsigned base = rb->range_base;
    out[base + RANGE_CUR] = (RegionReg){field[0], JIT_INVALID_VALUE, RT_INT, false, RT_NONE, false};
    out[base + RANGE_STEP] = (RegionReg){field[2], JIT_INVALID_VALUE, RT_INT, false, RT_NONE, false};
    out[base + RANGE_COUNT] = (RegionReg){field[3], JIT_INVALID_VALUE, RT_INT, false, RT_NONE, false};
}

/* The header: continue while values are left. The loop variable is unchanged;
 * a dict scan advances past tombstones even when it reaches the end. */
static int region_range_header(RegionBuild* rb, RegionBlock* blk, int pc, RegBytecode word) {
    const unsigned base = rb->range_base;
    const RegionReg* cur = &rb->st[base + RANGE_CUR];
    const RegionReg* step = &rb->st[base + RANGE_STEP];
    const RegionReg* count = &rb->st[base + RANGE_COUNT];
    if(cur->type != RT_INT || step->type != RT_INT || count->type != RT_INT || cur->ival == JIT_INVALID_VALUE ||
       step->ival == JIT_INVALID_VALUE || count->ival == JIT_INVALID_VALUE) {
        rb->range_off = true; /* build again iterating in memory */
        rb->retry = true;
        return -1;
    }
    /* The interpreter redoes this iteration from here (see region_range_body). */
    rb->range_state = region_state(rb, rb->st, pc);
    rb->range_cur = cur->ival;
    JitImmediate zero = {0};
    JitValueId more;
    if(rb->range_kind == RANGE_ITER_DICT || rb->range_kind == RANGE_ITER_ITEMS) {
        /* A dict: the next live entry, while before the end. */
        const JitValueId scan[2] = {cur->ival, count->ival};
        const JitValueId live = jit_builder_emit_value(rb->builder, JIT_OP_DICT_NEXT, region_type(RT_INT), scan, 2,
                                                       zero, 0);
        rb->range_cur = live;
        rb->st[base + RANGE_CUR] = (RegionReg){live, JIT_INVALID_VALUE, RT_INT, true, RT_NONE, false};
        const JitValueId compare[2] = {live, count->ival};
        more = jit_builder_emit_value(rb->builder, JIT_OP_LT_I64, region_type(RT_BOOL), compare, 2, zero, 0);
    } else if(rb->range_kind != RANGE_ITER_RANGE) {
        /* A list or tuple: while the index is below the length. */
        const JitValueId compare[2] = {cur->ival, count->ival};
        more = jit_builder_emit_value(rb->builder, JIT_OP_LT_I64, region_type(RT_BOOL), compare, 2, zero, 0);
    } else {
        /* The count is unsigned (a range may hold up to 2^64 - 1 values): only
         * compared with zero. */
        const JitValueId compare[2] = {count->ival, jit_builder_const_i64(rb->builder, 0)};
        more = jit_builder_emit_value(rb->builder, JIT_OP_NE_I64, region_type(RT_BOOL), compare, 2, zero, 0);
    }
    blk->term = TERM_BRANCH;
    blk->cond = more;
    blk->succ[0] = pc + 1;
    blk->succ[1] = pc + RBC_SBX(word);
    return 1;
}

/* The iterated value into R[a+1]: kept pending (never written by itself)
 * when only the MOVE after the header reads it, which then drops it. */
static void region_write_item(RegionBuild* rb, unsigned item_reg, JitValueId value, uint8_t type) {
    const bool store = rb->body_store;
    if(item_reg == rb->range_item_dead) rb->body_store = false;
    region_write(rb, item_reg, value, type);
    rb->body_store = store;
}

/* The value at `addr` (an entry's key or value) into register `reg`: as its
 * consumer's number (guarded: another type redoes the step), or copied. */
static void region_iter_item(RegionBuild* rb, unsigned reg, JitValueId addr, py_Type use) {
    JitBuilder* builder = rb->builder;
    if(use == tp_int || use == tp_float) {
        JitImmediate expected = {.u32 = (uint32_t)use};
        const uint8_t rt = use == tp_float ? RT_FLOAT : RT_INT;
        const JitValueId item = jit_builder_emit_value(builder, JIT_OP_ITEM_LOAD, region_type(rt), &addr, 1, expected, 0);
        region_def(rb, item)->resume_state = rb->range_state;
        region_write_item(rb, reg, item, rt);
        return;
    }
    region_unshare(rb, reg);
    region_retire(rb, reg);
    JitImmediate copy = {.u32 = 0};
    const JitInstId load = jit_builder_emit(builder, JIT_OP_ITEM_LOAD, jit_type_unknown(JIT_TYPE_VOID), &addr, 1, copy,
                                            reg);
    jit_region_inst(rb->region, load)->effects |= JIT_EFFECT_WRITE_RUNTIME | JIT_EFFECT_BARRIER;
    if(rb->st[reg].pending) rb->deferred++;
    rb->st[reg] = (RegionReg){JIT_INVALID_VALUE, JIT_INVALID_VALUE, RT_NONE, false, RT_NONE, false};
}

/* The body's first block: the loop variable gets the current, which advances
 * by the step, and one value fewer is left. An overflowing advance (past the
 * end of the ints: the last value) or count (2^63 values left) resumes the
 * interpreter before the iteration, with the current written back. */
static void region_range_body(RegionBuild* rb) {
    const unsigned base = rb->range_base;
    const RegionReg* step = &rb->st[base + RANGE_STEP];
    const RegionReg* count = &rb->st[base + RANGE_COUNT];
    const RegBytecode word = c11__getitem(RegBytecode, &rb->code->code, rb->first);
    JitBuilder* builder = rb->builder;
    /* The iteration's own arithmetic never overflows: pointers into a dict's
     * entries, an index below a length, the count of values left (unsigned,
     * only compared with zero). The range's current + step can: it is written
     * back into the iterator, which clamps it (RangeIterator__advance). */
    JitImmediate wraps = {.u32 = TINYJIT_INT_WRAPS};
    if(rb->range_kind == RANGE_ITER_DICT || rb->range_kind == RANGE_ITER_ITEMS) {
        /* A dict: the live entry's key or value (items: both, into the
         * unpack's targets), then the entry after it. */
        jit_builder_set_source(builder, rb->first, -1);
        if(rb->range_kind == RANGE_ITER_ITEMS) {
            const unsigned key_reg = RBC_A(c11__getitem(RegBytecode, &rb->code->code, rb->first + 1));
            const JitValueId at_key[2] = {rb->range_cur, jit_builder_const_i64(builder, (int64_t)offsetof(DictEntry, key))};
            const JitValueId at_val[2] = {rb->range_cur, jit_builder_const_i64(builder, (int64_t)offsetof(DictEntry, val))};
            const JitValueId key = jit_builder_emit_value(builder, JIT_OP_ADD_I64, region_type(RT_INT), at_key, 2, wraps, 0);
            region_def(rb, key)->resume_state = rb->range_state;
            const JitValueId val = jit_builder_emit_value(builder, JIT_OP_ADD_I64, region_type(RT_INT), at_val, 2, wraps, 0);
            region_def(rb, val)->resume_state = rb->range_state;
            region_iter_item(rb, key_reg, key, region_use_type(rb->code, rb->kind, rb->first + 2, key_reg));
            region_iter_item(rb, key_reg + 1u, val, region_use_type(rb->code, rb->kind, rb->first + 2, key_reg + 1u));
        } else {
            const JitValueId at[2] = {rb->range_cur, step->ival};
            const JitValueId addr = jit_builder_emit_value(builder, JIT_OP_ADD_I64, region_type(RT_INT), at, 2, wraps, 0);
            region_def(rb, addr)->resume_state = rb->range_state;
            const unsigned item_reg = RBC_A(word) + 1u;
            region_iter_item(rb, item_reg, addr, region_use_type(rb->code, rb->kind, rb->first + 1, item_reg));
        }
        const JitValueId after[2] = {rb->range_cur, jit_builder_const_i64(builder, (int64_t)sizeof(DictEntry))};
        const JitValueId next = jit_builder_emit_value(builder, JIT_OP_ADD_I64, region_type(RT_INT), after, 2, wraps, 0);
        region_def(rb, next)->resume_state = rb->range_state;
        jit_builder_set_source(builder, rb->first + 1, -1);
        rb->st[base + RANGE_CUR] = (RegionReg){next, JIT_INVALID_VALUE, RT_INT, true, RT_NONE, false};
        return;
    }
    if(rb->range_kind != RANGE_ITER_RANGE) {
        /* A list or tuple: the item at the index (as its consumer's number, or
         * copied into the loop variable), then the next index. */
        const unsigned item_reg = RBC_A(word) + 1u;
        jit_builder_set_source(builder, rb->first, -1);
        /* ITEM_LOAD of (items, index): the header proved index < length. */
        const JitValueId at[2] = {step->ival, rb->range_cur};
        const py_Type use = region_use_type(rb->code, rb->kind, rb->first + 1, item_reg);
        if(use == tp_int || use == tp_float) {
            JitImmediate expected = {.u32 = (uint32_t)use};
            expected.u32 |= rb->range_storage;
            const uint8_t rt = use == tp_float ? RT_FLOAT : RT_INT;
            const JitValueId item = jit_builder_emit_value(builder, JIT_OP_ITEM_LOAD, region_type(rt), at, 2,
                                                           expected, 0);
            region_def(rb, item)->resume_state = rb->range_state;
            const JitValueId fewer[2] = {rb->range_cur, rb->one};
            const JitValueId next = jit_builder_emit_value(builder, JIT_OP_ADD_I64, region_type(RT_INT), fewer, 2,
                                                           wraps, 0);
            region_def(rb, next)->resume_state = rb->range_state;
            jit_builder_set_source(builder, rb->first + 1, -1);
            region_write_item(rb, item_reg, item, rt);
            rb->st[base + RANGE_CUR] = (RegionReg){next, JIT_INVALID_VALUE, RT_INT, true, RT_NONE, false};
            return;
        }
        region_unshare(rb, item_reg);
        region_retire(rb, item_reg);
        JitImmediate copy = {.u32 = rb->range_storage};
        const JitInstId load = jit_builder_emit(builder, JIT_OP_ITEM_LOAD, jit_type_unknown(JIT_TYPE_VOID), at, 2,
                                                copy, item_reg);
        jit_region_inst(rb->region, load)->effects |= JIT_EFFECT_WRITE_RUNTIME | JIT_EFFECT_BARRIER;
        if(rb->st[item_reg].pending) rb->deferred++;
        rb->st[item_reg] = (RegionReg){JIT_INVALID_VALUE, JIT_INVALID_VALUE, RT_NONE, false, RT_NONE, false};
        const JitValueId fewer[2] = {rb->range_cur, rb->one};
        const JitValueId next = jit_builder_emit_value(builder, JIT_OP_ADD_I64, region_type(RT_INT), fewer, 2, wraps, 0);
        region_def(rb, next)->resume_state = rb->range_state;
        jit_builder_set_source(builder, rb->first + 1, -1);
        rb->st[base + RANGE_CUR] = (RegionReg){next, JIT_INVALID_VALUE, RT_INT, true, RT_NONE, false};
        return;
    }
    region_write_item(rb, RBC_A(word) + 1u, rb->range_cur, RT_INT);
    jit_builder_set_source(builder, rb->first, -1);
    const JitValueId advance[2] = {rb->range_cur, step->ival};
    JitImmediate range_step = {.u32 = JIT_IMM_INT_RANGE_STEP};
    const JitValueId next = jit_builder_emit_value(builder, JIT_OP_ADD_I64, region_type(RT_INT), advance, 2, range_step, 0);
    region_def(rb, next)->resume_state = rb->range_state;
    const JitValueId fewer[2] = {count->ival, rb->one};
    const JitValueId left = jit_builder_emit_value(builder, JIT_OP_SUB_I64, region_type(RT_INT), fewer, 2, wraps, 0);
    region_def(rb, left)->resume_state = rb->range_state;
    jit_builder_set_source(builder, rb->first + 1, -1);
    rb->range_next = next;
    rb->range_step = step->ival;
    rb->st[base + RANGE_CUR] = (RegionReg){next, JIT_INVALID_VALUE, RT_INT, true, RT_NONE, false};
    rb->st[base + RANGE_COUNT] = (RegionReg){left, JIT_INVALID_VALUE, RT_INT, true, RT_NONE, false};
}

/* The iterated value's register R[a+1] when nothing but the MOVE right after
 * the header reads it (that MOVE names the loop variable): the region then
 * never writes it (UINT32_MAX otherwise). */
static unsigned region_iter_target_dead(const RegionBuild* rb) {
    const RegCode* code = rb->code;
    const unsigned item = RBC_A(c11__getitem(RegBytecode, &code->code, rb->first)) + 1u;
    const RegBytecode next = c11__getitem(RegBytecode, &code->code, rb->first + 1);
    /* The MOVE naming the loop variable, or the STORE_GLOBAL of a module-level
     * loop variable (JitEa__reads knows the implicit register ranges of calls
     * and builds, so a temporary qualifies too). */
    const bool move = RBC_OP(next) == RBC_MOVE && RBC_B(next) == item && RBC_A(next) != item;
    const bool global = RBC_OP(next) == RBC_STORE_GLOBAL && RBC_A(next) == item;
    if(!move && !global) return UINT32_MAX;
    for(int pc = 0; pc < code->code.length; pc++) {
        if(pc == rb->first || pc == rb->first + 1) continue;
        const RegBytecode w = c11__getitem(RegBytecode, &code->code, pc);
        if(RBC_OP(w) == RBC_SUPER_DATA) continue;
        /* Any instruction that may read it keeps it (an immediate operand
         * equal to its number does not: `x * 4` with the item in R[4]). */
        if(JitEa__reads(code, pc, item)) return UINT32_MAX;
    }
    return item;
}

/* Can the range loop at `first` be iterated in registers? Its body's first
 * block must be reached only from the header (it applies the iteration). */
static bool region_range_fits(const RegionBuild* rb) {
    const RegCode* code = rb->code;
    const RegBytecode word = c11__getitem(RegBytecode, &code->code, rb->first);
    const RegOpcode op = RBC_OP(word);
    /* Lists, tuples, dicts: their storage and size are read once per entry. */
    const bool sequence = (op == RBC_FOR_LIST || op == RBC_FOR_TUPLE || op == RBC_FOR_UNPACK) && rb->no_python;
    const bool dict = (op == RBC_FOR_DICT || (op == RBC_FOR_DICT_UNPACK && region_dict_items_unpack(code, rb->first))) &&
                      rb->no_python;
    if(!rb->loop || rb->range_off || (op != RBC_FOR_RANGE && !sequence && !dict) ||
       RBC_A(word) + 1u >= (unsigned)code->nregs || rb->first + 1 >= rb->last || !rb->member[1])
        return false;
    for(int k = 0; k < rb->side_count; k++)
        if(rb->side_pc[k] == rb->first + 1) return false;
    for(int pc = rb->first + 1; pc < rb->last; pc += instruction_width(code, pc)) {
        int targets[2];
        const int count = rb->member[pc - rb->first] ? branch_targets(code, pc, targets) : 0;
        for(int i = 0; i < count; i++)
            if(targets[i] == rb->first + 1) return false;
    }
    /* Holes jump back into members only through side entries (checked above). */
    return true;
}

static int region_instruction(RegionBuild* rb, RegionBlock* blk, int pc) {
    const RegCode* code = rb->code;
    const RegBytecode word = c11__getitem(RegBytecode, &code->code, pc);
    const RegOpcode op = RBC_OP(word);
    const unsigned a = RBC_A(word), b = RBC_B(word), c = RBC_C(word);
    const unsigned nregs = (unsigned)code->nregs;
    JitBuilder* builder = rb->builder;
    if(rb->call_of[pc - rb->first] >= 0)
        return rb->call_of[pc - rb->first] == pc ? region_dunder(rb, blk, pc) : region_call_start(rb, pc, word);
    jit_builder_set_source(builder, rb->window_start >= 0 ? rb->window_start : pc, -1);
    if(is_load_attr(op)) {
        /* A field: a number typed for its consumer, else copied (region_capable). */
        TinyRegionField field;
        const py_Type use = region_use_type(code, rb->kind, pc + 1, a);
        if(a >= nregs || !region_field_site(code, pc, &field)) return -1;
        const int index = region_field_index(rb, &field);
        if(index < 0) return -1;
        if(use == 0) {
            region_copy_field(rb, a, index, pc);
            return 0;
        }
        const uint8_t type = use == tp_float ? RT_FLOAT : RT_INT;
        region_write(rb, a, region_load_field(rb, a, index, type, pc), type);
        return 0;
    }
    if(is_load_subscr(op)) return region_subscript(rb, pc, word) ? 0 : -1;
    if(op == RBC_BUILD_LIST || op == RBC_BUILD_TUPLE) return region_build_seq(rb, word) ? 0 : -1;
    if(op == RBC_STORE_SUBSCR)
        return region_seq_store(rb, pc, word) || region_list_store(rb, pc, word) ? 0 : -1;
    if(op == RBC_CONTAINS || op == RBC_NOT_CONTAINS) return region_dict_contains(rb, pc, word) ? 0 : -1;
    if(op == RBC_UNPACK_SEQUENCE) {
        /* After a dict items step in registers: already done (region_range_body). */
        if(rb->range_reg >= 0 && rb->range_kind == RANGE_ITER_ITEMS && pc == rb->first + 1) return 0;
        return region_unpack(rb, pc, word) ? 0 : -1;
    }
    switch(op) {
        case RBC_NOP: return 0;
        case RBC_LOAD_NIL:
            if(rb->window_start != pc - 1 || a != RBC_A(c11__getitem(RegBytecode, &code->code, pc - 1)) + 1u) return -1;
            region_forget(rb, a);
            return 0;
        case RBC_CALL: case RBC_CALL_IC:
            return rb->window_call == pc ? region_inline_call(rb, pc, word) : -1;
        case RBC_NEG: return region_neg(rb, pc, word) ? 0 : -1;
        case RBC_INVERT: {
            if(a >= nregs || b >= nregs) return -1;
            const JitValueId input = region_int(rb, b, pc);
            JitImmediate zero = {0};
            const JitValueId result = jit_builder_emit_value(builder, JIT_OP_NOT_I64,
                region_type(RT_INT), &input, 1, zero, 0);
            region_write(rb, a, result, RT_INT);
            return 0;
        }
        case RBC_NOT: {
            if(a >= nregs || b >= nregs) return -1;
            const bool floating = rb->kind[pc] == TINYJIT_SITE_FLOAT_ISLAND;
            const JitValueId inputs[2] = {
                floating ? region_float(rb, b, tp_float, pc) : region_int(rb, b, pc),
                floating ? jit_builder_const_f64(builder, 0.0) : jit_builder_const_i64(builder, 0)
            };
            JitImmediate zero = {0};
            const JitValueId result = jit_builder_emit_value(builder, numeric_mir_opcode(op, floating),
                region_type(RT_BOOL), inputs, 2, zero, 0);
            region_write(rb, a, result, RT_BOOL);
            return 0;
        }
        case RBC_LOAD_I16:
            if(a >= nregs) return -1;
            region_write(rb, a, jit_builder_const_i64(builder, RBC_SBX(word)), RT_INT);
            return 0;
        case RBC_LOAD_BOOL:
            if(a >= nregs || b > 1u || c != 0u) return -1;
            region_write(rb, a, jit_builder_const_bool(builder, b != 0u), RT_BOOL);
            return 0;
        case RBC_LOAD_CONST: {
            if(a >= nregs || RBC_BX(word) >= rb->source->consts.length) return -1;
            const py_TValue* value = c11__at(py_TValue, &rb->source->consts, RBC_BX(word));
            if(value->type == tp_int) region_write(rb, a, jit_builder_const_i64(builder, value->_i64), RT_INT);
            else if(value->type == tp_float) region_write(rb, a, jit_builder_const_f64(builder, value->_f64), RT_FLOAT);
            else return -1;
            return 0;
        }
        case RBC_MOVE: {
            if(a >= nregs || b >= nregs) return -1;
            const RegionReg src = rb->st[b];
            if(src.type == RT_VOBJ) {
                region_alias_virtual(rb, a, b);
                return 0;
            }
            if(src.type != RT_NONE && src.type != RT_RAW && region_value(&src) != JIT_INVALID_VALUE) {
                region_write(rb, a, region_value(&src), src.type);
                if(src.type == RT_INT) rb->st[a].fval = src.fval;
                if(rb->range_reg >= 0 && pc == rb->first + 1 && b == rb->range_item_dead) {
                    /* Nothing reads the iterated value's register any more. */
                    region_unshare(rb, b);
                    rb->st[b] = (RegionReg){JIT_INVALID_VALUE, JIT_INVALID_VALUE, RT_NONE, false, RT_NONE, false};
                    rb->deferred++;
                }
                return 0;
            }
            /* An unknown value (an object) in memory: another name for it,
             * copied only if something observes the destination. */
            const unsigned origin = region_source(rb, b);
            if(origin == a) return 0; /* it already holds that value */
            if(rb->st[origin].type == RT_NONE && !rb->st[origin].pending && !region_alias(rb, a)) {
                region_unshare(rb, a);
                region_retire(rb, a);
                if(rb->st[a].pending) rb->deferred++;
                rb->st[a] = (RegionReg){(JitValueId)origin, JIT_INVALID_VALUE, RT_COPY, true, RT_NONE, false};
                return 0;
            }
            /* A boxed value, or an int only in memory (a loop variable the body may
             * not even read): copy the register itself; its type stays known. */
            region_flush(rb, b);
            mir_store_register(builder, rb->dummy, a, 3u, b);
            rb->st[a] = rb->st[b];
            rb->st[a].pending = false;
            return 0;
        }
        case RBC_JUMP:
            blk->term = TERM_JUMP;
            blk->succ[0] = pc + RBC_SBX(word);
            return 1;
        case RBC_JUMP_IF_TRUE: case RBC_JUMP_IF_FALSE:
        case RBC_JUMP_IF_TRUE_OR_POP: case RBC_JUMP_IF_FALSE_OR_POP: {
            if(a >= nregs) return -1;
            const RegionReg* r = &rb->st[a];
            JitImmediate zero = {0};
            JitValueId cond;
            if(r->type == RT_BOOL && r->ival != JIT_INVALID_VALUE) {
                cond = r->ival;
            } else if(r->type == RT_INT) {
                const JitValueId inputs[2] = {region_int(rb, a, pc), jit_builder_const_i64(builder, 0)};
                cond = jit_builder_emit_value(builder, JIT_OP_NE_I64, region_type(RT_BOOL), inputs, 2, zero, 0);
            } else if(r->type == RT_FLOAT && r->fval != JIT_INVALID_VALUE) {
                /* NaN is truthy: NE is the unordered-or-not-equal condition. */
                const JitValueId inputs[2] = {r->fval, jit_builder_const_f64(builder, 0.0)};
                cond = jit_builder_emit_value(builder, JIT_OP_NE_F64, region_type(RT_BOOL), inputs, 2, zero, 0);
            } else if(r->type != RT_VOBJ) {
                /* A value in memory: its truth inline, for the types the hot
                 * loop's frame shows (region_truth_plan). */
                TinyTruthPlan plan;
                unsigned src = region_source(rb, a);
                if(src >= nregs) src = a;
                if(!region_truth_plan(rb->code, rb->source, pc, a, &plan)) return -1;
                region_flush(rb, src);
                const JitStateId state = region_state(rb, rb->st, pc);
                if(plan.always_count > 0) {
                    /* The classes' lack of __bool__ / __len__, by type_version. */
                    if(rb->no_python) rb->entry_version = true;
                    else region_load(rb, 0, TINYJIT_VERSION_CHECK, RT_INT, state);
                }
                JitImmediate types = {.u64 = 0};
                for(int i = 0; i < plan.always_count; i++) types.u64 |= (uint64_t)(uint16_t)plan.always[i] << (16 * i);
                cond = jit_builder_emit_value(builder, JIT_OP_TRUTH, region_type(RT_BOOL), NULL, 0, types, src);
                region_def(rb, cond)->resume_state = state;
            } else {
                return -1; /* generic truthiness */
            }
            const bool when = op == RBC_JUMP_IF_TRUE || op == RBC_JUMP_IF_TRUE_OR_POP;
            const int target = pc + RBC_SBX(word);
            blk->term = TERM_BRANCH;
            blk->cond = cond;
            blk->succ[0] = when ? target : pc + 1;
            blk->succ[1] = when ? pc + 1 : target;
            return 1;
        }
        case RBC_CMP_BRANCH: case RBC_CMP_I8_BRANCH: {
            const bool imm = op == RBC_CMP_I8_BRANCH;
            const RegBytecode ext = c11__getitem(RegBytecode, &code->code, pc + 1);
            const RegOpcode cmp = compare_from_code(c);
            py_Type types[2];
            if(a >= nregs || (!imm && b >= nregs) || cmp == RBC_NOP || !region_compare_types(code, pc, types))
                return -1;
            /* Int pairs keep all 64 bits; mixed pairs compare as F64 like the interpreter. */
            const bool floating = !(types[0] == tp_int && types[1] == tp_int);
            JitValueId inputs[2];
            if(floating) {
                inputs[0] = region_float(rb, a, types[0], pc);
                inputs[1] = imm ? jit_builder_const_f64(builder, (double)(int8_t)b) : region_float(rb, b, types[1], pc);
            } else {
                inputs[0] = region_int(rb, a, pc);
                inputs[1] = imm ? jit_builder_const_i64(builder, (int8_t)b) : region_int(rb, b, pc);
            }
            JitImmediate zero = {0};
            const JitValueId cond = jit_builder_emit_value(builder, numeric_mir_opcode(cmp, floating),
                                                           region_type(RT_BOOL), inputs, 2, zero, 0);
            const bool on_true = (c & REG_CMP_BRANCH_TRUE) != 0;
            const int target = pc + 1 + RBC_SBX(ext), other = pc + 2 + RBC_A(ext);
            blk->term = TERM_BRANCH;
            blk->cond = cond;
            blk->succ[0] = on_true ? target : other;
            blk->succ[1] = on_true ? other : target;
            return 1;
        }
        case RBC_FOR_DICT: case RBC_FOR_DICT_UNPACK:
            /* Only stepped in registers (no memory step for dict iterators here). */
            if(rb->range_reg >= 0 && pc == rb->first && blk->start == pc) return region_range_header(rb, blk, pc, word);
            return -1;
        case RBC_FOR_ITER: case RBC_FOR_RANGE: case RBC_FOR_LIST: case RBC_FOR_TUPLE: case RBC_FOR_UNPACK: {
            if(rb->range_reg >= 0 && pc == rb->first && blk->start == pc)
                return region_range_header(rb, blk, pc, word);
            if(op == RBC_FOR_UNPACK) { /* only iterated in registers */
                jit_trace(NULL, "region pc=%d: FOR_UNPACK not in registers (range_reg=%d range_off=%d no_python=%d member1=%d loop=%d sides=%d)",
                          pc, rb->range_reg, (int)rb->range_off, (int)rb->no_python, (int)rb->member[1], (int)rb->loop, rb->side_count);
                if(jit_trace_enabled()) {
                    for(int k = 0; k < rb->side_count; k++) jit_trace(NULL, "  side entry pc=%d", rb->side_pc[k]);
                    for(int q = rb->first; q < rb->last; q += instruction_width(rb->code, q))
                        if(!rb->member[q - rb->first]) jit_trace(NULL, "  hole pc=%d", q);
                }
                return -1;
            }
            if(blk->start != pc || a + 1u >= nregs ||
               (pc != rb->first && !rb->inner_header[blk - rb->blocks]))
                return -1;
            /* An exhausted iterator leaves the loop variable as it was. */
            region_flush(rb, a); /* the iterator is stepped in memory */
            region_flush(rb, a + 1u);
            region_unshare(rb, a + 1u);
            const JitStateId state = region_state(rb, rb->st, pc);
            JitImmediate kind = {.u32 = (uint32_t)op};
            const JitValueId has = jit_builder_emit_value(builder, JIT_OP_ITER_NEXT, region_type(RT_BOOL),
                                                          NULL, 0, kind, a);
            JitInst* inst = region_def(rb, has);
            /* Advances a range/list/tuple iterator in place and writes R[a + 1]; no call. */
            inst->effects = JIT_EFFECT_READ_HEAP | JIT_EFFECT_WRITE_HEAP | JIT_EFFECT_WRITE_RUNTIME;
            inst->resume_state = state;
            /* Range iterators only produce ints. */
            rb->st[a + 1u] = (RegionReg){JIT_INVALID_VALUE, JIT_INVALID_VALUE,
                                         op == RBC_FOR_RANGE || op == RBC_FOR_ITER ? RT_INT : RT_NONE, false, RT_NONE, false};
            blk->term = TERM_BRANCH;
            blk->cond = has;
            blk->succ[0] = pc + 1;
            blk->succ[1] = pc + RBC_SBX(word);
            return 1;
        }
        default:
            if(rb->kind[pc] == TINYJIT_SITE_ISLAND || rb->kind[pc] == TINYJIT_SITE_FLOAT_ISLAND)
                return region_numeric(rb, pc, word) ? 0 : -1;
            if(is_region_global(op)) return region_global(rb, pc, word);
            return -1;
    }
}

/* Member blocks and side entries of [first, last). */
static bool region_find_blocks(RegionBuild* rb) {
    const RegCode* code = rb->code;
    bool leader[TINYJIT_REGION_MAX_CODE] = {false};
    bool side[TINYJIT_REGION_MAX_CODE] = {false};
    leader[0] = true;
    rb->loop = false;
    for(int pc = 0; pc < code->code.length; pc += instruction_width(code, pc)) {
        int targets[2];
        const int count = branch_targets(code, pc, targets);
        const bool src_member = pc >= rb->first && pc < rb->last && rb->member[pc - rb->first];
        for(int i = 0; i < count; i++) {
            const int t = targets[i];
            if(t < rb->first || t >= rb->last || !rb->member[t - rb->first]) continue;
            if(t == rb->first) {
                if(src_member) rb->loop = true;
                continue;
            }
            leader[t - rb->first] = true;
            if(!src_member) side[t - rb->first] = true;
        }
    }
    for(int pc = rb->first, prev = -1; pc < rb->last; prev = pc, pc += instruction_width(code, pc)) {
        const int at = pc - rb->first;
        if(!rb->member[at]) continue;
        if(rb->entry[pc]) leader[at] = true;
        if(prev >= 0 && !rb->member[prev - rb->first]) {
            /* Coming back from a hole. */
            leader[at] = true;
            if(falls_through(RBC_OP(c11__getitem(RegBytecode, &code->code, prev)))) side[at] = true;
        }
        int targets[2];
        const int width = instruction_width(code, pc);
        if(branch_targets(code, pc, targets) != 0 && pc + width < rb->last) leader[at + width] = true;
    }
    rb->block_count = 0;
    rb->side_count = 0;
    for(int pc = rb->first; pc < rb->last; pc += instruction_width(code, pc)) {
        const int at = pc - rb->first;
        rb->block_at[at] = -1;
        if(instruction_width(code, pc) == 2) rb->block_at[at + 1] = -1;
        if(!rb->member[at]) {
            if(rb->block_count > 0 && rb->blocks[rb->block_count - 1].end > pc)
                rb->blocks[rb->block_count - 1].end = pc;
            continue;
        }
        if(!leader[at] && rb->block_count > 0 && rb->blocks[rb->block_count - 1].end > pc) continue;
        if(rb->block_count == TINYJIT_REGION_MAX_BLOCKS) return false;
        if(rb->block_count > 0 && rb->blocks[rb->block_count - 1].end > pc) rb->blocks[rb->block_count - 1].end = pc;
        RegionBlock* blk = &rb->blocks[rb->block_count];
        memset(blk, 0, sizeof(*blk));
        blk->start = pc;
        blk->end = rb->last;
        rb->block_at[at] = (int8_t)rb->block_count++;
        if(side[at]) rb->side_pc[rb->side_count++] = pc;
    }
    /* Inner loops: member backedges to members after the first PC. */
    memset(rb->inner_header, 0, sizeof(rb->inner_header));
    memset(rb->loop_depth, 0, sizeof(rb->loop_depth));
    for(int pc = rb->first; pc < rb->last; pc += instruction_width(code, pc)) {
        if(!rb->member[pc - rb->first]) continue;
        int targets[2];
        const int count = branch_targets(code, pc, targets);
        for(int i = 0; i < count; i++) {
            const int t = targets[i];
            if(t <= rb->first || t > pc || t >= rb->last || !rb->member[t - rb->first]) continue;
            int latch = -1; /* the block containing pc */
            for(int b = 0; b < rb->block_count; b++)
                if(rb->blocks[b].start <= pc) latch = b;
            const int h = region_block_of(rb, t);
            if(h <= 0 || latch < h || rb->blocks[h].start != t) return false;
            if(!rb->inner_header[h] || rb->inner_end[h] < latch) rb->inner_end[h] = latch;
            rb->inner_header[h] = true;
        }
    }
    for(int h = 1; h < rb->block_count; h++) {
        if(!rb->inner_header[h]) continue;
        for(int b = h; b <= rb->inner_end[h]; b++) rb->loop_depth[b]++;
        /* A profiled inner header stays an entry: the interpreter may enter
         * the compiled code there (a long inner loop) through a side entry. */
        bool profiled = false, side_already = false;
        c11__foreach(RegLoopProfile, &code->loop_profiles, loop) profiled |= loop->header_pc == rb->blocks[h].start;
        for(int k = 0; k < rb->side_count; k++) side_already |= rb->side_pc[k] == rb->blocks[h].start;
        if(profiled && !side_already) {
            if(rb->side_count == TINYJIT_REGION_MAX_BLOCKS) return false;
            rb->side_pc[rb->side_count++] = rb->blocks[h].start;
        }
    }
    return rb->block_count > 0;
}

/* A read of `reg` expecting `type` (0: any) merged into the requirements. */
static void region_need(uint8_t* need, unsigned reg, uint8_t type) {
    if(type == RT_NONE) return;
    if(need[reg] == RT_NONE) need[reg] = type;
    else if(need[reg] != type) need[reg] = RT_CONFLICT;
}

static void region_merge_type(uint8_t* types, unsigned reg, uint8_t type) {
    if(types[reg] == RT_NONE) types[reg] = type;
    else if(types[reg] != type) types[reg] = RT_CONFLICT;
}

/*
 * Registers a loop region checks once in its preheader: read before written
 * on some path from the header (backward liveness over the member blocks),
 * read as one numeric type and only ever written with that type. Registers
 * written with one type but never read before being written in an iteration
 * are carried raw instead.
 */
static void region_choose_hoists(RegionBuild* rb) {
    const RegCode* code = rb->code;
    const unsigned nregs = (unsigned)code->nregs;
    memset(rb->hoist, 0, sizeof(rb->hoist));
    memset(rb->lazy, 0, sizeof(rb->lazy));
    memset(rb->raw, 0, sizeof(rb->raw));
    memset(rb->written, 0, sizeof(rb->written));
    memset(rb->in_loop, 0, sizeof(rb->in_loop));
    rb->loop_side_entries = 0;
    rb->hoisted = rb->carried = 0;
    const unsigned nstate = rb->nstate;
    uint8_t need[TINYJIT_REGION_STATE] = {0}, wtype[TINYJIT_REGION_STATE] = {0};
    bool iterator[TINYJIT_REGION_STATE] = {false};
    unsigned moves[TINYJIT_REGION_MAX_CODE][2];
    int move_count = 0;
    /* STORE_GLOBAL: global <- register. Unlike register moves, an int loop
     * variable is read into a value (region_global), so it keeps its type. */
    unsigned stores[TINYJIT_REGION_MAX_CODE][2];
    int store_count = 0;
    uint64_t use[TINYJIT_REGION_MAX_BLOCKS][TINYJIT_REGION_SET_WORDS];
    uint64_t def[TINYJIT_REGION_MAX_BLOCKS][TINYJIT_REGION_SET_WORDS];
    int succ[TINYJIT_REGION_MAX_BLOCKS][2];
    memset(use, 0, sizeof(use));
    memset(def, 0, sizeof(def));
    for(int b = 0; b < rb->block_count; b++) {
        const RegionBlock* blk = &rb->blocks[b];
        succ[b][0] = succ[b][1] = -1;
        bool falls = true;
        for(int pc = blk->start; pc < blk->end; pc += instruction_width(code, pc)) {
            const RegBytecode word = c11__getitem(RegBytecode, &code->code, pc);
            const RegOpcode op = RBC_OP(word);
            const unsigned a = RBC_A(word), x = RBC_B(word), y = RBC_C(word);
            unsigned reads[TINYJIT_VIRTUAL_FIELDS + 2];
            uint8_t read_types[TINYJIT_VIRTUAL_FIELDS + 2];
            memset(read_types, RT_NONE, sizeof(read_types));
            int nreads = 0;
            int written = -1;
            uint8_t write_type = RT_CONFLICT;
            if(rb->kind[pc] == TINYJIT_SITE_ISLAND || rb->kind[pc] == TINYJIT_SITE_FLOAT_ISLAND) {
                const bool floating = rb->kind[pc] == TINYJIT_SITE_FLOAT_ISLAND;
                py_Type types[2] = {tp_int, tp_int};
                if(floating && is_identity_op(op)) types[0] = types[1] = tp_float;
                else if(floating && (op == RBC_NEG || op == RBC_NOT)) types[0] = tp_float;
                else if(floating) profile_float_inputs(code, pc, op, types);
                reads[nreads] = x;
                read_types[nreads++] = types[0] == tp_float ? RT_FLOAT : RT_INT;
                if(op != RBC_NEG && op != RBC_INVERT && op != RBC_NOT &&
                   !is_arith_i8(op) && !is_compare_i8(op)) {
                    reads[nreads] = y;
                    read_types[nreads++] = types[1] == tp_float ? RT_FLOAT : RT_INT;
                }
                written = (int)a;
                write_type = is_boolean_result(op) ? RT_BOOL : floating ? RT_FLOAT : RT_INT;
            } else {
                switch(op) {
                    case RBC_LOAD_I16: written = (int)a; write_type = RT_INT; break;
                    case RBC_LOAD_BOOL: written = (int)a; write_type = RT_BOOL; break;
                    case RBC_NEG: {
                        const uint8_t type = region_neg_type(code, pc) == tp_float ? RT_FLOAT : RT_INT;
                        reads[nreads] = x;
                        read_types[nreads++] = type;
                        written = (int)a;
                        write_type = type;
                        break;
                    }
                    case RBC_LOAD_CONST: {
                        const py_Type type = c11__at(py_TValue, &rb->source->consts, RBC_BX(word))->type;
                        written = (int)a;
                        write_type = type == tp_float ? RT_FLOAT : RT_INT;
                        break;
                    }
                    case RBC_MOVE:
                        reads[nreads++] = x;
                        written = (int)a;
                        write_type = RT_NONE; /* the source's type, resolved below */
                        if(move_count < TINYJIT_REGION_MAX_CODE) {
                            moves[move_count][0] = a;
                            moves[move_count++][1] = x;
                        }
                        break;
                    case RBC_JUMP_IF_TRUE: case RBC_JUMP_IF_FALSE:
                    case RBC_JUMP_IF_TRUE_OR_POP: case RBC_JUMP_IF_FALSE_OR_POP:
                        reads[nreads++] = a;
                        break;
                    case RBC_CMP_BRANCH: case RBC_CMP_I8_BRANCH: {
                        py_Type types[2] = {tp_int, tp_int};
                        /* Without numeric feedback it is an inlined operator on objects: any values. */
                        const bool numbers = region_compare_types(code, pc, types) || op == RBC_CMP_I8_BRANCH;
                        const bool floating = !(types[0] == tp_int && types[1] == tp_int);
                        reads[nreads] = a;
                        read_types[nreads++] = !numbers ? RT_NONE : floating && types[0] == tp_float ? RT_FLOAT : RT_INT;
                        if(op == RBC_CMP_BRANCH) {
                            reads[nreads] = x;
                            read_types[nreads++] = !numbers ? RT_NONE : floating && types[1] == tp_float ? RT_FLOAT : RT_INT;
                        }
                        break;
                    }
                    case RBC_UNPACK_SEQUENCE: {
                        /* The pair a dict items step in registers gives (region_dict_items_unpack). */
                        if(rb->range_reg >= 0 && rb->range_kind == RANGE_ITER_ITEMS && pc == rb->first + 1 &&
                           a + 1u < nregs) {
                            const py_Type key_use = region_use_type(code, rb->kind, pc + 1, a);
                            const py_Type val_use = region_use_type(code, rb->kind, pc + 1, a + 1u);
                            written = (int)a;
                            write_type = key_use == tp_int ? RT_INT : key_use == tp_float ? RT_FLOAT : RT_CONFLICT;
                            rset_add(def[b], a + 1u);
                            rb->written[a + 1u] = true;
                            region_merge_type(wtype, a + 1u,
                                              val_use == tp_int ? RT_INT : val_use == tp_float ? RT_FLOAT : RT_CONFLICT);
                            break;
                        }
                        /* A sequence in place (region_unpack): reads the source, writes every target. */
                        uint32_t imm;
                        if(!region_unpack_site(code, rb->source, pc, &imm)) break;
                        reads[nreads++] = x;
                        for(unsigned i = 0; i < y; i++) {
                            const py_Type use = region_use_type(code, rb->kind, pc + 1, a + i);
                            const uint8_t t = use == tp_int ? RT_INT : use == tp_float ? RT_FLOAT : RT_CONFLICT;
                            if(i == 0) {
                                written = (int)a;
                                write_type = t;
                            } else {
                                rset_add(def[b], a + i);
                                rb->written[a + i] = true;
                                region_merge_type(wtype, a + i, t);
                            }
                        }
                        break;
                    }
                    case RBC_FOR_DICT: case RBC_FOR_DICT_UNPACK:
                    case RBC_FOR_ITER: case RBC_FOR_RANGE: case RBC_FOR_LIST: case RBC_FOR_TUPLE:
                        reads[nreads] = a;
                        read_types[nreads++] = RT_CONFLICT;
                        written = (int)a + 1;
                        write_type = op == RBC_FOR_RANGE || op == RBC_FOR_ITER ? RT_INT : RT_CONFLICT;
                        if(rb->range_reg == (int)a && pc == rb->first && rb->range_kind != RANGE_ITER_RANGE) {
                            /* An iterator stepped in registers: items as their consumer reads them. */
                            const py_Type use = region_use_type(code, rb->kind, pc + 1, a + 1u);
                            write_type = use == tp_int ? RT_INT : use == tp_float ? RT_FLOAT : RT_CONFLICT;
                        }
                        if(a + 1u < nregs) iterator[a] = true;
                        /* A range iterated in registers gives an int value, not memory. */
                        if(a + 1u < nregs && !(rb->range_reg == (int)a && pc == rb->first)) iterator[a + 1u] = true;
                        break;
                    case RBC_STORE_GLOBAL: {
                        const int k = region_global_slot(rb, pc);
                        reads[nreads++] = a; /* any value */
                        if(k < 0) break;
                        written = (int)nregs + k;
                        write_type = RT_NONE; /* the source's type, resolved below */
                        if(store_count < TINYJIT_REGION_MAX_CODE) {
                            stores[store_count][0] = (unsigned)written;
                            stores[store_count++][1] = a;
                        }
                        break;
                    }
                    case RBC_CALL: case RBC_CALL_IC:
                        written = (int)a; /* an inlined call's result: any value */
                        break;
                    default:
                        if(is_region_global_load(op)) {
                            const int k = region_global_slot(rb, pc);
                            const uint8_t type = region_global_type(code, rb->source, pc);
                            if(k >= 0) {
                                reads[nreads] = nregs + (unsigned)k;
                                read_types[nreads++] = type;
                            }
                            written = (int)a;
                            write_type = type;
                        } else if(is_load_attr(op)) {
                            const py_Type use = region_use_type(code, rb->kind, pc + 1, a);
                            reads[nreads++] = a;
                            written = (int)a;
                            write_type = use == tp_float ? RT_FLOAT : use == tp_int ? RT_INT : RT_CONFLICT;
                        } else if(op == RBC_BUILD_LIST || op == RBC_BUILD_TUPLE) {
                            /* A virtual list or tuple of the items read. */
                            for(unsigned i = 0; i < y && i < TINYJIT_VIRTUAL_FIELDS; i++) reads[nreads++] = x + i;
                            written = (int)a;
                        } else if(op == RBC_CONTAINS || op == RBC_NOT_CONTAINS) {
                            reads[nreads++] = x;
                            reads[nreads] = y;
                            read_types[nreads++] = region_dict_site(code, pc, true) == DICT_KEY_INT ? RT_INT : RT_NONE;
                            written = (int)a;
                            write_type = RT_BOOL;
                        } else if(op == RBC_STORE_SUBSCR) {
                            reads[nreads++] = a;
                            reads[nreads++] = x;
                            reads[nreads] = y;
                            if(region_store_list_site(code, rb->source, pc)) read_types[nreads] = RT_INT;
                            nreads++;
                        } else if(is_load_subscr(op)) {
                            /* Container (any value) and int index; the item as its consumer uses it. */
                            const py_Type use = region_use_type(code, rb->kind, pc + 1, a);
                            reads[nreads++] = x;
                            reads[nreads] = y;
                            /* An int index, or a dict key of the profiled kind. */
                            read_types[nreads++] = region_item_type(code, pc) != 0 ||
                                                           region_dict_site(code, pc, false) == DICT_KEY_INT
                                                       ? RT_INT
                                                       : RT_NONE;
                            written = (int)a;
                            write_type = use == tp_float ? RT_FLOAT : use == tp_int ? RT_INT : RT_CONFLICT;
                        } else if(region_dunder_name(op) != 0) {
                            /* An inlined operator: reads both operands, writes any value. */
                            reads[nreads++] = x;
                            reads[nreads++] = y;
                            written = (int)a;
                        }
                        break;
                }
            }
            for(int i = 0; i < nreads; i++) {
                if(reads[i] >= nstate) continue;
                region_need(need, reads[i], read_types[i]);
                if(!rset_test(def[b], reads[i])) rset_add(use[b], reads[i]);
            }
            if(written >= 0 && (unsigned)written < nstate) {
                rset_add(def[b], (unsigned)written);
                rb->written[written] = true;
                if(write_type != RT_NONE) region_merge_type(wtype, (unsigned)written, write_type);
            }
            int targets[2];
            const int count = branch_targets(code, pc, targets);
            if(count > 0) {
                for(int i = 0; i < count && i < 2; i++) succ[b][i] = region_block_of(rb, targets[i]);
                /* Conditional transfers also fall through (FOR_* and JUMP_IF_* to pc + 1). */
                if(op != RBC_JUMP && op != RBC_CMP_BRANCH && op != RBC_CMP_I8_BRANCH)
                    succ[b][1] = region_block_of(rb, pc + 1);
                falls = false;
                break;
            }
        }
        if(falls) succ[b][0] = region_block_of(rb, blk->end);
    }
    memset(rb->inner_written, 0, sizeof(rb->inner_written));
    memset(rb->inner_live, 0, sizeof(rb->inner_live));
    memcpy(rb->block_def, def, sizeof(rb->block_def));
    for(int h = 1; h < rb->block_count; h++) {
        if(!rb->inner_header[h]) continue;
        const int end = rb->inner_end[h];
        for(int b = h; b <= end; b++)
            for(int w = 0; w < TINYJIT_REGION_SET_WORDS; w++) rb->inner_written[h][w] |= def[b][w];
        /* Liveness inside the inner loop alone. */
        uint64_t live[TINYJIT_REGION_MAX_BLOCKS][TINYJIT_REGION_SET_WORDS];
        memset(live, 0, sizeof(live));
        for(bool changed = true; changed;) {
            changed = false;
            for(int b = end; b >= h; b--) {
                uint64_t in[TINYJIT_REGION_SET_WORDS] = {0};
                for(int k = 0; k < 2; k++) {
                    const int s = succ[b][k];
                    if(s < h || s > end) continue;
                    for(int w = 0; w < TINYJIT_REGION_SET_WORDS; w++) in[w] |= live[s][w];
                }
                for(int w = 0; w < TINYJIT_REGION_SET_WORDS; w++) {
                    const uint64_t next = use[b][w] | (in[w] & ~def[b][w]);
                    if(next != live[b][w]) {
                        live[b][w] = next;
                        changed = true;
                    }
                }
            }
        }
        memcpy(rb->inner_live[h], live[h], sizeof(rb->inner_live[h]));
    }
    /* A move writes its source's type; sources the region never writes are
     * unknown, and copies of an iterator's output stay in memory. */
    for(int round = 0; round < 4; round++) {
        for(int i = 0; i < move_count; i++) {
            const unsigned dst = moves[i][0], src = moves[i][1];
            if(dst >= nregs || src >= nregs) continue;
            if(!rb->written[src] || iterator[src]) region_merge_type(wtype, dst, RT_CONFLICT);
            else if(wtype[src] != RT_NONE) region_merge_type(wtype, dst, wtype[src]);
        }
    }
    for(int i = 0; i < move_count; i++)
        if(moves[i][0] < nregs && wtype[moves[i][0]] == RT_NONE) wtype[moves[i][0]] = RT_CONFLICT;
    /* Globals: a store keeps a numeric source's type; other sources are copied. */
    for(int i = 0; i < store_count; i++) {
        const unsigned g = stores[i][0], src = stores[i][1];
        if(src >= nregs) continue;
        if(!rb->written[src] || wtype[src] == RT_NONE) region_merge_type(wtype, g, RT_CONFLICT);
        else region_merge_type(wtype, g, wtype[src]);
    }
    for(unsigned reg = 0; reg < nstate; reg++) {
        const uint8_t t = wtype[reg] == RT_INT || wtype[reg] == RT_FLOAT ? wtype[reg]
                          : wtype[reg] == RT_NONE && (need[reg] == RT_INT || need[reg] == RT_FLOAT) ? need[reg]
                                                                                                   : RT_NONE;
        rb->entry_type[reg] = iterator[reg] || !region_survives(rb, reg) || region_alias(rb, reg) ? RT_NONE : t;
    }
    if(!rb->loop) return;
    /* Checks are only worth hoisting for reads inside the loop: liveness over
     * the blocks that reach a backedge. A register read only after the loop
     * (by code still in the region) is carried raw instead, so an unbound or
     * non-numeric value there never fails the loop's entry. */
    bool* in_loop = rb->in_loop;
    for(bool grew = true; grew;) {
        grew = false;
        for(int b = 0; b < rb->block_count; b++) {
            if(in_loop[b]) continue;
            for(int k = 0; k < 2; k++) {
                const int s = succ[b][k];
                if(s == 0 || (s > 0 && in_loop[s])) {
                    in_loop[b] = grew = true;
                    break;
                }
            }
        }
    }
    for(int k = 0; k < rb->side_count; k++) {
        const int s = region_block_of(rb, rb->side_pc[k]);
        if(s >= 0 && in_loop[s]) rb->loop_side_entries++;
    }
    uint64_t loop_live[TINYJIT_REGION_MAX_BLOCKS][TINYJIT_REGION_SET_WORDS];
    memset(loop_live, 0, sizeof(loop_live));
    for(bool changed = true; changed;) {
        changed = false;
        for(int b = rb->block_count - 1; b >= 0; b--) {
            if(!in_loop[b]) continue;
            uint64_t in[TINYJIT_REGION_SET_WORDS] = {0};
            for(int k = 0; k < 2; k++) {
                const int s = succ[b][k];
                if(s < 0 || !in_loop[s]) continue;
                for(int w = 0; w < TINYJIT_REGION_SET_WORDS; w++) in[w] |= loop_live[s][w];
            }
            for(int w = 0; w < TINYJIT_REGION_SET_WORDS; w++) {
                const uint64_t next = use[b][w] | (in[w] & ~def[b][w]);
                if(next != loop_live[b][w]) {
                    loop_live[b][w] = next;
                    changed = true;
                }
            }
        }
    }
    memcpy(rb->header_live, loop_live[0], sizeof(rb->header_live));
    int last_backedge = rb->first;
    for(int pc = rb->first; pc < rb->last; pc += instruction_width(code, pc)) {
        int targets[2];
        const int count = rb->member[pc - rb->first] ? branch_targets(code, pc, targets) : 0;
        for(int i = 0; i < count; i++)
            if(targets[i] == rb->first) last_backedge = pc;
    }
    unsigned gprs = 0, fprs = 0;
    for(unsigned reg = 0; reg < nstate; reg++) {
        if(!region_survives(rb, reg) || rb->excluded[reg] || iterator[reg] || region_alias(rb, reg) ||
           region_is_range(rb, reg))
            continue;
        /* A previous attempt saw the loop bring it back as one type. */
        const bool promoted = rb->promote[reg] == RT_INT || rb->promote[reg] == RT_FLOAT;
        uint8_t type = promoted ? rb->promote[reg] : need[reg];
        if(promoted && rset_test(loop_live[0], reg)) {
            rb->hoist[reg] = type;
            rb->hoisted++;
            if(type == RT_FLOAT) fprs++;
            else gprs++;
            continue;
        }
        if(promoted) continue; /* not read before written: carried raw below */
        if(!rset_test(loop_live[0], reg)) {
            /* A global the loop writes with one numeric type before reading it:
             * checked to have that type on entry (its value from the iterations
             * before) and carried as one value, cheaper than raw words. */
            /* Written in the loop's span: blocks before a call (a hole) reach the
             * backedge through a side entry, so they are not in_loop. */
            bool loop_written = false;
            for(int b = 0; b < rb->block_count && !loop_written; b++)
                loop_written = rb->blocks[b].start <= last_backedge && rset_test(def[b], reg);
            if(!region_is_global(rb, reg) || !loop_written) continue;
            type = wtype[reg];
        }
        if(type != RT_INT && type != RT_FLOAT) continue;
        if(wtype[reg] != RT_NONE && wtype[reg] != type) continue;
        rb->hoist[reg] = type;
        rb->hoisted++;
        if(type == RT_FLOAT) fprs++;
        else gprs++;
    }
    /* The range loop's variable (see RegionBuild::range_var). */
    rb->range_var = UINT32_MAX;
    if(rb->range_reg >= 0 && rb->range_kind == RANGE_ITER_RANGE && rb->range_item_dead != UINT32_MAX &&
       rb->first + 1 < rb->last) {
        const RegBytecode next = c11__getitem(RegBytecode, &code->code, rb->first + 1);
        const unsigned var = RBC_A(next);
        bool ok = RBC_OP(next) == RBC_MOVE && var < nregs && (int)var != rb->range_reg &&
                  region_survives(rb, var) && rb->hoist[var] == RT_NONE &&                   !rb->excluded[var] && rb->vcarry[var] == 0 && !region_alias(rb, var) &&
                  !rset_test(rb->header_live, var);
        for(int pc = rb->first; pc < rb->last && ok; pc += instruction_width(code, pc)) {
            if(pc == rb->first + 1 || !rb->member[pc - rb->first]) continue;
            if(JitEa__may_write(code, pc, var)) ok = false;
        }
        if(ok) rb->range_var = var;
    }
    /* A raw register holds two machine registers for the whole loop. It only
     * beats writing the local back on each backedge while the loop's values
     * and its body's temporaries still fit in registers. */
    /* The range state: current and count travel through header phis (the
     * loop writes them); the step only changes at side entries. All three
     * hold machine registers for the whole loop. */
    if(rb->range_reg >= 0) {
        for(unsigned i = 0; i < TINYJIT_RANGE_STATES; i++) rb->hoist[rb->range_base + i] = RT_INT;
        rb->written[rb->range_base + RANGE_CUR] = true;
        if(rb->range_kind == RANGE_ITER_RANGE) rb->written[rb->range_base + RANGE_COUNT] = true;
        rb->hoisted++;
        gprs += TINYJIT_RANGE_STATES;
    }
    for(unsigned reg = 0; reg < nstate; reg++) {
        if(!region_survives(rb, reg) || rb->hoist[reg] != RT_NONE || rb->excluded[reg] || iterator[reg] ||
           !rb->written[reg] || rset_test(loop_live[0], reg) || region_alias(rb, reg) || region_is_range(rb, reg) ||
           reg == rb->range_item_dead || reg == rb->range_var)
            continue;
        const uint8_t type = rb->promote[reg] != RT_NONE ? rb->promote[reg] : wtype[reg];
        if(type != RT_INT && type != RT_BOOL && type != RT_FLOAT) continue;
        const unsigned g = gprs + (type == RT_FLOAT ? 1u : 2u), f = fprs + (type == RT_FLOAT ? 1u : 0u);
        if(g > TINYJIT_REGION_RAW_GPRS || f > TINYJIT_REGION_RAW_FPRS) continue;
        gprs = g;
        fprs = f;
        rb->raw[reg] = type;
        rb->carried++;
    }

    /* Lazily carried locals (RegionBuild::lazy): int locals the body's first
     * block writes (so every iteration does, before any read), not carried
     * otherwise; one register each, plus one for the flag. */
    if(rb->loop && rb->flag_slot >= 0 && rb->block_count > 1 && rb->in_loop[1] && !rb->inner_header[1] &&
       rb->blocks[1].start == rb->blocks[0].end) {
        unsigned lazies = 0;
        for(unsigned reg = 0; reg < nregs && lazies < TINYJIT_REGION_LAZY_GPRS; reg++) {
            if(!region_survives(rb, reg) || rb->hoist[reg] != RT_NONE || rb->raw[reg] != RT_NONE || rb->excluded[reg] ||
               iterator[reg] || region_alias(rb, reg) || reg == rb->range_item_dead || reg == rb->range_var ||
               (rb->range_reg >= 0 && (int)reg == rb->range_reg) || !rb->written[reg] || rset_test(loop_live[0], reg) ||
               rb->vcarry[reg] != 0 || wtype[reg] != RT_INT || rb->promote[reg] != RT_NONE || !rset_test(def[1], reg))
                continue;
            rb->hoist[reg] = RT_INT;
            rb->lazy[reg] = true;
            rb->hoisted++;
            lazies++;
        }
        if(lazies > 0) {
            rb->hoist[rb->flag_slot] = RT_INT;
            rb->written[rb->flag_slot] = true;
        }
    }
}

static JitValueId region_phi(RegionBuild* rb, int b, unsigned reg, uint8_t part, uint8_t type,
                             uint32_t capacity) {
    /* Predecessors: two edges per block plus side entries. */
    JitValueId placeholder[4 * TINYJIT_REGION_MAX_BLOCKS + 2];
    if(capacity > 4 * TINYJIT_REGION_MAX_BLOCKS + 2) capacity = 4 * TINYJIT_REGION_MAX_BLOCKS + 2;
    for(uint32_t i = 0; i < capacity; i++) placeholder[i] = rb->dummy;
    JitImmediate zero = {0};
    const JitInstId inst = jit_builder_emit(rb->builder, JIT_OP_PHI, region_type(type), placeholder, capacity,
                                            zero, 0);
    RegionPhi phi = {b, reg, part, type == RT_FLOAT, inst, capacity, 0};
    FrontendArena__push(RegionPhi, rb->arena, &rb->phis, phi);
    return jit_region_inst(rb->region, inst)->result;
}

/* Join the predecessors' register states at the start of block `b`. Inner
 * loop headers also have `extra` backedge predecessors, built later: their
 * phis get room for them, and `memory_only` registers arrive in memory. */
static void region_merge(RegionBuild* rb, int b, int extra, const bool* memory_only) {
    const RegionReg* outs[3 * TINYJIT_REGION_MAX_BLOCKS];
    uint64_t* flush[3 * TINYJIT_REGION_MAX_BLOCKS];
    int from[3 * TINYJIT_REGION_MAX_BLOCKS]; /* the predecessor block (-1: a side entry) */
    bool joined[TINYJIT_REGION_STATE] = {false};
    int n = 0;
    memset(rb->phi_here, 0, sizeof(rb->phi_here));
    for(int p = 0; p < b; p++) {
        RegionBlock* blk = &rb->blocks[p];
        for(int slot = 0; slot < (blk->term == TERM_BRANCH ? 2 : 1); slot++) {
            if(blk->succ[slot] != rb->blocks[b].start) continue;
            outs[n] = blk->out;
            from[n] = p;
            flush[n++] = blk->flush[slot];
        }
    }
    for(int k = 0; k < rb->side_count; k++) {
        if(rb->side_pc[k] != rb->blocks[b].start) continue;
        outs[n] = rb->side_out[k];
        from[n] = -1;
        flush[n++] = NULL; /* nothing is pending at a side entry */
    }
    for(unsigned reg = 0; reg < rb->nstate; reg++) {
        RegionReg* m = &rb->st[reg];
        *m = (RegionReg){JIT_INVALID_VALUE, JIT_INVALID_VALUE, RT_NONE, false, RT_NONE, false};
        if(n == 0 || !region_survives(rb, reg)) continue; /* temporaries die */
        const RegionReg* f = &outs[0][reg];
        bool same_type = f->type != RT_NONE, valid = true, same_value = true, same_view = true, pending = false;
        bool carried = true, any_carried = false;
        for(int i = 0; i < n; i++) {
            const RegionReg* r = &outs[i][reg];
            carried &= r->carried;
            any_carried |= r->carried;
            same_type &= r->type == f->type;
            if(f->type == RT_RAW) {
                same_type &= r->raw == f->raw && r->ival == f->ival && r->fval == f->fval;
            } else {
                valid &= region_value(r) != JIT_INVALID_VALUE;
                same_value &= region_value(r) == region_value(f);
                same_view &= r->fval == f->fval;
            }
            pending |= r->pending;
        }
        if(memory_only != NULL && memory_only[reg]) {
            for(int i = 0; i < n; i++)
                if(outs[i][reg].pending && flush[i] != NULL) rset_add(flush[i], reg);
            continue;
        }
        if(any_carried && !rb->in_loop[b]) {
            /* A lazily carried local leaving the loop unwritten this time round
             * (on some path: the loop's end, or every path): real only if the
             * loop iterated, so the edges store it (under the flag where it is
             * carried) and code after the loop reads memory (RegionBuild::lazy). */
            for(int i = 0; i < n; i++)
                if(outs[i][reg].pending && flush[i] != NULL) rset_add(flush[i], reg);
            continue;
        }
        bool any_copy = false, same_copy = true;
        for(int i = 0; i < n; i++) {
            any_copy |= outs[i][reg].type == RT_COPY;
            same_copy &= outs[i][reg].type == RT_COPY && outs[i][reg].ival == f->ival;
        }
        if(any_copy) {
            /* A copy crosses a join only when every path copies the same register
             * (still unwritten there); inner headers also get backedges later. */
            if(same_copy && extra == 0) {
                *m = *f;
                continue;
            }
            for(int i = 0; i < n; i++)
                if(outs[i][reg].pending && flush[i] != NULL) rset_add(flush[i], reg);
            continue;
        }
        if(f->type == RT_VOBJ || (n > 0 && outs[n - 1][reg].type == RT_VOBJ)) {
            /* The same object (record) on every path: decided once all other
             * registers have chosen their writes (see below). */
            bool same_record = n > 1 && extra == 0 && f->type == RT_VOBJ &&
                               rb->vrec[f->ival].fresh == JIT_INVALID_VALUE;
            for(int i = 0; i < n && same_record; i++)
                same_record = outs[i][reg].type == RT_VOBJ && outs[i][reg].ival == f->ival && flush[i] != NULL;
            if(same_record) {
                joined[reg] = true;
                continue;
            }
            /* Otherwise virtual objects do not cross joins: each predecessor
             * builds its own (region_store_set gives every alias there the same
             * object). The fields stay known while every path holds the same record. */
            bool virtual_everywhere = true;
            for(int i = 0; i < n; i++) {
                const RegionReg* r = &outs[i][reg];
                virtual_everywhere &= r->type == RT_VOBJ && r->ival == f->ival;
                /* Inner loop headers (extra > 0) also get backedges later. */
                if(r->pending && (n > 1 || extra > 0) && flush[i] != NULL) rset_add(flush[i], reg);
            }
            if(n == 1 && extra == 0) {
                *m = *f; /* one predecessor: the object stays virtual */
            } else if(virtual_everywhere) {
                *m = *f;
                m->pending = false;
            }
            continue;
        }
        if(!same_type || !valid) {
            /* Not kept as one value: every predecessor still owing the write performs it. */
            for(int i = 0; i < n; i++)
                if(outs[i][reg].pending && flush[i] != NULL) rset_add(flush[i], reg);
            if(same_type && f->type != RT_RAW) m->type = f->type; /* known to be in memory */
            if(same_type && same_view && f->type == RT_INT && !pending) m->fval = f->fval;
            continue;
        }
        if(f->type == RT_RAW) {
            *m = *f;
            m->pending = pending;
            continue;
        }
        m->type = f->type;
        m->pending = pending;
        m->carried = carried;
        if(same_value) {
            m->ival = f->ival;
            m->fval = f->type == RT_FLOAT || same_view ? f->fval : JIT_INVALID_VALUE;
        } else {
            const JitValueId phi = region_phi(rb, b, reg, PHI_VALUE, f->type, (uint32_t)(n + extra));
            if(f->type == RT_FLOAT) m->fval = phi;
            else m->ival = phi;
            rb->phi_here[reg] = true;
        }
    }
    /*
     * Objects every path holds as one record. On each path it is still virtual,
     * or already built: before, or on the edge here because another register
     * naming it is written (region_store_set then builds it into every pending
     * alias). Virtual everywhere, it stays virtual; built everywhere, it is in
     * memory; mixed, one new record whose `fresh` flag (a phi, 0 where it was
     * built) says whether it still has to be built into its home.
     */
    int join_old[TINYJIT_REGION_MAX_VIRTUALS], join_new[TINYJIT_REGION_MAX_VIRTUALS], njoin = 0;
    for(unsigned reg = 0; reg < rb->nstate; reg++) {
        if(!joined[reg]) continue;
        const int rec = (int)outs[0][reg].ival;
        uint64_t built_blocks = 0;
        bool all = true, none = true;
        for(int i = 0; i < n; i++) {
            bool made = !outs[i][reg].pending;
            for(unsigned x = 0; x < rb->nstate && !made; x++)
                made = outs[i][x].type == RT_VOBJ && (int)outs[i][x].ival == rec && outs[i][x].pending &&
                       rset_test(flush[i], x);
            if(made && from[i] >= 0) built_blocks |= UINT64_C(1) << from[i];
            all &= made;
            none &= !made;
        }
        RegionReg* m = &rb->st[reg];
        *m = outs[0][reg];
        if(none || all) {
            m->pending = none;
            continue;
        }
        int k = 0;
        while(k < njoin && join_old[k] != rec) k++;
        if(k == njoin) {
            if(njoin == TINYJIT_REGION_MAX_VIRTUALS || rb->vrec_count == TINYJIT_REGION_MAX_VIRTUALS) {
                rb->overflow = true;
                continue;
            }
            RegionVirtual v = rb->vrec[rec];
            v.home = (int16_t)reg; /* the first name: it holds the object where it was built */
            v.fresh = region_phi(rb, b, reg, PHI_JOIN_FRESH, RT_INT, (uint32_t)(n + extra));
            c11__at(RegionPhi, &rb->phis, rb->phis.length - 1)->built = built_blocks;
            join_old[njoin] = rec;
            join_new[njoin++] = rb->vrec_count;
            rb->vrec[rb->vrec_count++] = v;
        }
        m->ival = (JitValueId)join_new[k];
        m->pending = true;
    }
}

static JitValueId region_phi_input(const RegionBuild* rb, const RegionPhi* phi, const RegionReg* r);

static const RegionPhi* region_phi_at(const RegionBuild* rb, int b, unsigned reg, uint8_t part) {
    c11__foreach(RegionPhi, &rb->phis, phi) {
        if(phi->block == b && phi->reg == reg && phi->part == part) return phi;
    }
    return NULL;
}

/*
 * The state at inner loop header `h`: the forward predecessors' join, plus
 * phis for the registers the inner loop writes while they hold a value (raw
 * words included); those are pending on entry. Registers the loop writes
 * without a value here, or that conflicted before, arrive in memory.
 */
static bool region_enter_inner(RegionBuild* rb, int h) {
    const unsigned nstate = rb->nstate;
    const int extra = 2 * (rb->inner_end[h] - h + 1);
    region_merge(rb, h, extra, rb->inner_excluded);
    const uint32_t capacity = (uint32_t)(2 * h + rb->side_count + extra);
    for(unsigned reg = 0; reg < nstate; reg++) {
        if(!region_survives(rb, reg) || !rset_test(rb->inner_written[h], reg) || rb->inner_excluded[reg]) continue;
        RegionReg* m = &rb->st[reg];
        if(m->type == RT_RAW) {
            const JitValueId header = region_phi(rb, h, reg, PHI_RAW_HEADER, RT_INT, capacity);
            const JitValueId payload = region_phi(rb, h, reg, PHI_RAW_PAYLOAD, m->raw, capacity);
            *m = (RegionReg){header, payload, RT_RAW, true, m->raw, false};
        } else if((m->type == RT_INT || m->type == RT_BOOL || m->type == RT_FLOAT) &&
                  region_value(m) != JIT_INVALID_VALUE) {
            if(!rb->phi_here[reg]) {
                const JitValueId phi = region_phi(rb, h, reg, PHI_VALUE, m->type, capacity);
                if(m->type == RT_FLOAT) m->fval = phi;
                else m->ival = phi;
            }
            if(m->type != RT_FLOAT) m->fval = JIT_INVALID_VALUE;
            m->pending = true;
        } else {
            *m = (RegionReg){JIT_INVALID_VALUE, JIT_INVALID_VALUE, RT_NONE, false, RT_NONE, false};
        }
    }
    rb->header_in[h] = FrontendArena__alloc(&rb->scratch, sizeof(RegionReg) * nstate);
    if(rb->header_in[h] == NULL) return false;
    memcpy(rb->header_in[h], rb->st, sizeof(RegionReg) * nstate);
    return true;
}

static bool region_same_state(const RegionReg* a, const RegionReg* b) {
    if(a->type != b->type) return false;
    if(a->type == RT_RAW) return a->raw == b->raw && a->ival == b->ival && a->fval == b->fval;
    if(a->type == RT_COPY) return a->ival == b->ival;
    return region_value(a) == region_value(b);
}

/*
 * Backedges into inner headers: each value a header phi receives must have
 * its type (else rb->inner_conflict names the register), and a pending
 * register the header does not hold the same way is written on the edge.
 */
static bool region_check_inner_backedges(RegionBuild* rb) {
    for(int b = 0; b < rb->block_count; b++) {
        RegionBlock* blk = &rb->blocks[b];
        for(int slot = 0; slot < (blk->term == TERM_BRANCH ? 2 : 1); slot++) {
            const int s = region_block_of(rb, blk->succ[slot]);
            if(s <= 0 || s > b || !rb->inner_header[s] || rb->blocks[s].start != blk->succ[slot]) continue;
            const RegionReg* in = rb->header_in[s];
            for(unsigned reg = 0; reg < rb->nstate; reg++) {
                if(!region_survives(rb, reg)) continue;
                const RegionReg* r = &blk->out[reg];
                bool has_phi = false;
                for(uint8_t part = PHI_VALUE; part <= PHI_RAW_PAYLOAD; part++) {
                    const RegionPhi* phi = region_phi_at(rb, s, reg, part);
                    if(phi == NULL) continue;
                    has_phi = true;
                    if(region_phi_input(rb, phi, r) == JIT_INVALID_VALUE) {
                        rb->inner_conflict = (int)reg;
                        return false;
                    }
                }
                if(has_phi) continue;
                if(r->pending && !(in[reg].pending && region_same_state(&in[reg], r)))
                    rset_add(blk->flush[slot], reg);
            }
        }
    }
    return true;
}

static JitBlockId region_new_block(RegionBuild* rb, int src, uint32_t frequency) {
    const JitBlockId id = jit_region_add_block(rb->region, frequency, 0);
    FrontendArena__push(int, rb->arena, &rb->mir_src, src);
    return id;
}

/* Execution weight of block `b` for the allocator: deeper loops run more. */
static uint32_t region_frequency(const RegionBuild* rb, int b) {
    uint32_t frequency = rb->loop ? TINYJIT_REGION_LOOP_FREQUENCY : 1u;
    for(uint8_t d = 0; d < rb->loop_depth[b] && frequency < (1u << 20); d++) frequency *= TINYJIT_REGION_LOOP_FREQUENCY;
    return frequency;
}

/* Checked registers the loop header receives through a phi: those the loop
 * writes, and all of them once side entries reload them (a side entry
 * reaches the header with its own loaded value). */
static bool region_hoist_phi(const RegionBuild* rb, unsigned reg) {
    return rb->hoist[reg] != RT_NONE && (rb->written[reg] || rb->loop_side_entries > 0);
}

/* A backedge state can feed the header phis of carried object `reg`: the same
 * class with the same field types, named by no other state that outlives the
 * iteration (the header would give each its own object). */
static bool region_carry_fits(const RegionBuild* rb, const RegionReg* out, unsigned reg) {
    const RegionReg* r = &out[reg];
    if(r->type != RT_VOBJ) return false;
    const RegionVirtual* v = &rb->vrec[r->ival];
    if(v->plan + 1u != rb->vcarry[reg]) return false;
    const TinyVirtualPlan* plan = &rb->data.vplans[v->plan];
    for(int i = 0; i < plan->nfields; i++)
        if(v->ftype[i] != rb->vcarry_ftype[reg][i]) return false;
    for(unsigned other = 0; other < rb->nstate; other++) {
        if(other == reg || out[other].type != RT_VOBJ || out[other].ival != r->ival) continue;
        if(region_survives(rb, other) && (out[other].pending || rb->vcarry[other] != 0)) return false;
    }
    return true;
}

/* Registers whose value the loop header receives through a phi. */
static bool region_header_phi(const RegionBuild* rb, unsigned reg) {
    return region_hoist_phi(rb, reg) || rb->raw[reg] != RT_NONE || (rb->loop && rb->vcarry[reg] != 0);
}

/* The MIR successor of edge `slot` of block `b`, creating edge/exit blocks. */
static JitBlockId region_edge(RegionBuild* rb, int b, int slot) {
    RegionBlock* blk = &rb->blocks[b];
    const int target = blk->succ[slot];
    const int s = region_block_of(rb, target);
    const RegionReg* out = blk->out;
    const unsigned nstate = rb->nstate;
    const uint32_t frequency = region_frequency(rb, b);
    JitBuilder* builder = rb->builder;
    if(s > 0 && s <= b && rb->inner_header[s] && rb->blocks[s].start == target) {
        /* Inner backedge: write what the header does not hold, then poll. */
        const JitBlockId edge = region_new_block(rb, b, frequency);
        jit_builder_set_block(builder, edge);
        jit_builder_set_source(builder, blk->branch_pc, -1);
        RegionReg carried[TINYJIT_REGION_STATE];
        bool mask[TINYJIT_REGION_STATE] = {false};
        for(unsigned reg = 0; reg < nstate; reg++) {
            carried[reg] = out[reg];
            mask[reg] = rset_test(blk->flush[slot], reg);
        }
        region_store_set(rb, carried, mask);
        jit_builder_set_source(builder, target, -1);
        const JitStateId state = region_state(rb, carried, target);
        JitImmediate zero = {0};
        const JitInstId poll = jit_builder_emit(builder, JIT_OP_POLL, jit_type_unknown(JIT_TYPE_VOID),
                                                NULL, 0, zero, rb->data.allocates ? 1u : 0u);
        JitInst* inst = jit_region_inst(rb->region, poll);
        inst->effects = JIT_EFFECT_READ_RUNTIME | JIT_EFFECT_WRITE_RUNTIME;
        inst->resume_state = state;
        jit_builder_jump(builder, rb->blocks[s].mir);
        return edge;
    }
    /* The range loop ending into code the region still covers: its variable
     * is written back on the way (see RANGE_VAR_SYNC). */
    const bool range_var_sync = b == 0 && slot == 1 && rb->range_var != UINT32_MAX && rb->range_reg >= 0 &&
                                out[rb->range_base + RANGE_CUR].ival != JIT_INVALID_VALUE &&
                                out[rb->range_base + RANGE_STEP].ival != JIT_INVALID_VALUE;
    if(s > 0) {
        bool any = range_var_sync;
        for(int w = 0; w < TINYJIT_REGION_SET_WORDS; w++) any |= blk->flush[slot][w] != 0;
        if(!any) return rb->blocks[s].mir;
        const JitBlockId edge = region_new_block(rb, b, frequency);
        jit_builder_set_block(builder, edge);
        jit_builder_set_source(builder, blk->branch_pc, -1);
        if(range_var_sync) {
            const JitValueId operands[2] = {out[rb->range_base + RANGE_CUR].ival, out[rb->range_base + RANGE_STEP].ival};
            JitImmediate zero = {0};
            jit_builder_emit(builder, JIT_OP_RANGE_VAR_SYNC, jit_type_unknown(JIT_TYPE_VOID), operands, 2, zero,
                             rb->range_var | ((uint32_t)rb->range_reg << 8));
        }
        RegionReg written[TINYJIT_REGION_STATE];
        bool mask[TINYJIT_REGION_STATE] = {false};
        for(unsigned reg = 0; reg < nstate; reg++) {
            written[reg] = out[reg];
            mask[reg] = rset_test(blk->flush[slot], reg);
        }
        region_store_set(rb, written, mask);
        jit_builder_jump(builder, rb->blocks[s].mir);
        return edge;
    }
    if(s == 0) {
        /* Backedge: write what the header does not carry, then poll. */
        const JitBlockId edge = region_new_block(rb, b, frequency);
        jit_builder_set_block(builder, edge);
        jit_builder_set_source(builder, blk->branch_pc, -1);
        RegionReg carried[TINYJIT_REGION_STATE];
        bool mask[TINYJIT_REGION_STATE] = {false};
        for(unsigned reg = 0; reg < nstate; reg++) {
            carried[reg] = out[reg];
            mask[reg] = out[reg].pending && !region_header_phi(rb, reg) && region_survives(rb, reg) &&
                        reg != rb->range_var && /* rewritten by the next FOR_RANGE, synced when the loop ends */
                        !(reg < TINYJIT_MAX_REGS && rb->header_dead[reg]); /* dead until rewritten */
        }
        region_store_set(rb, carried, mask);
        /* Dead temporaries are dropped, not written. */
        for(unsigned reg = 0; reg < nstate; reg++)
            if(carried[reg].pending && !region_header_phi(rb, reg)) carried[reg].pending = false;
        jit_builder_set_source(builder, rb->first, -1);
        const JitStateId state = region_state(rb, carried, rb->first);
        JitImmediate zero = {0};
        const JitInstId poll = jit_builder_emit(builder, JIT_OP_POLL, jit_type_unknown(JIT_TYPE_VOID),
                                                NULL, 0, zero, rb->data.allocates ? 1u : 0u);
        JitInst* inst = jit_region_inst(rb->region, poll);
        inst->effects = JIT_EFFECT_READ_RUNTIME | JIT_EFFECT_WRITE_RUNTIME; /* no call: values stay in registers */
        inst->resume_state = state;
        jit_builder_jump(builder, rb->blocks[0].mir);
        return edge;
    }
    const JitBlockId exit = region_new_block(rb, -2, 1u);
    jit_builder_set_block(builder, exit);
    jit_builder_set_source(builder, blk->branch_pc, -1);
    if(range_var_sync) {
        /* The loop ends here: its variable holds the last value produced. */
        const JitValueId operands[2] = {out[rb->range_base + RANGE_CUR].ival, out[rb->range_base + RANGE_STEP].ival};
        JitImmediate zero = {0};
        jit_builder_emit(builder, JIT_OP_RANGE_VAR_SYNC, jit_type_unknown(JIT_TYPE_VOID), operands, 2, zero,
                         rb->range_var | ((uint32_t)rb->range_reg << 8));
    }
    RegionReg left[TINYJIT_REGION_STATE];
    bool mask[TINYJIT_REGION_STATE] = {false};
    for(unsigned reg = 0; reg < nstate; reg++) {
        left[reg] = out[reg];
        mask[reg] = out[reg].pending && region_observable(rb, target, reg);
    }
    region_store_set(rb, left, mask);
    JitImmediate zero = {0};
    jit_builder_emit(builder, JIT_OP_RETURN, jit_type_unknown(JIT_TYPE_VOID), NULL, 0, zero,
                     (uint32_t)target + 1u);
    return exit;
}

/* The value a predecessor state contributes to one part of a phi. */
static JitValueId region_phi_input(const RegionBuild* rb, const RegionPhi* phi, const RegionReg* r) {
    if(phi->part == PHI_VALUE) return phi->floating ? r->fval : r->ival;
    if(phi->part >= PHI_FRESH) {
        /* A carried virtual object: the same class, with its fields' types. */
        if(r->type != RT_VOBJ || rb->vcarry[phi->reg] == 0) return JIT_INVALID_VALUE;
        const RegionVirtual* v = &rb->vrec[r->ival];
        if(v->plan + 1u != rb->vcarry[phi->reg]) return JIT_INVALID_VALUE;
        if(phi->part == PHI_FRESH) return v->fresh == JIT_INVALID_VALUE ? rb->one : v->fresh;
        const unsigned i = phi->part - PHI_FIELD0;
        return v->ftype[i] == rb->vcarry_ftype[phi->reg][i] ? v->field[i] : JIT_INVALID_VALUE;
    }
    const uint8_t raw = rb->raw[phi->reg];
    if(r->type == RT_RAW) return r->raw == raw ? (phi->part == PHI_RAW_HEADER ? r->ival : r->fval) : JIT_INVALID_VALUE;
    if(r->type != raw || region_value(r) == JIT_INVALID_VALUE) return JIT_INVALID_VALUE;
    return phi->part == PHI_RAW_HEADER ? rb->header_word[raw] : region_value(r);
}

static void region_reset(RegionBuild* rb) {
    for(int b = 0; b < rb->block_count; b++) {
        rb->blocks[b].out = NULL;
    }
    for(int k = 0; k < rb->side_count; k++) {
        rb->side_out[k] = NULL;
    }
    for(int b = 0; b < TINYJIT_REGION_MAX_BLOCKS; b++) {
        rb->header_in[b] = NULL;
    }
    FrontendArena__reset(&rb->scratch);
    rb->inner_conflict = -1;
    c11_vector__clear(&rb->phis);
    c11_vector__clear(&rb->callee_phis);
    c11_vector__clear(&rb->mir_src);
    c11_vector__clear(&rb->exit_regs);
    c11_vector__clear(&rb->exit_offset);
    rb->deferred = 0;
    rb->cut = -1;
    rb->conflict = -1;
    rb->window_start = rb->window_call = -1;
    rb->range_reg = -1;
    rb->range_item_dead = UINT32_MAX;
    rb->range_var = UINT32_MAX;
    rb->flag_slot = -1;
    rb->range_cur = JIT_INVALID_VALUE;
    rb->range_next = JIT_INVALID_VALUE;
    rb->range_step = JIT_INVALID_VALUE;
    rb->range_state = JIT_INVALID_STATE;
    rb->body_store = false;
    rb->dict_cache.valid = false;
    rb->dict_cache_block = -1;
}

/* Loads of the checked registers (and raw words of carried ones) entering at
 * `pc`. Side entries after the loop load nothing: values are read on demand. */
static void region_entry_state(RegionBuild* rb, RegionReg* out, int pc, bool raw, bool checked) {
    const unsigned nstate = rb->nstate;
    jit_builder_set_source(rb->builder, pc, -1);
    for(unsigned reg = 0; reg < nstate; reg++) {
        out[reg] = (RegionReg){JIT_INVALID_VALUE, JIT_INVALID_VALUE, RT_NONE, false, RT_NONE, false};
        if(region_is_range(rb, reg)) continue; /* below */
        if(region_is_flag(rb, reg)) {
            /* Not iterated yet (any entry begins a run). */
            out[reg] = (RegionReg){rb->dummy, JIT_INVALID_VALUE, RT_INT, false, RT_NONE, false};
            continue;
        }
        if(checked && rb->hoist[reg] != RT_NONE && rb->lazy[reg] && raw) {
            /* The preheader: the value is dead until the body writes the local
             * (exits store it only once the loop iterated), so any value does:
             * the zero constant, the same for every lazy local, which lets two
             * of them written with the same value share one phi. A side entry
             * below has a real value and checks it like any hoisted register. */
            out[reg] = (RegionReg){rb->dummy, JIT_INVALID_VALUE, RT_INT, false, RT_NONE, false};
        } else if(checked && rb->hoist[reg] != RT_NONE) {
            /* Nothing is pending yet: a failed check resumes at the entry PC. */
            const bool f = rb->hoist[reg] == RT_FLOAT;
            const JitValueId value = region_load(rb, reg, (uint32_t)(f ? tp_float : tp_int), rb->hoist[reg],
                                                 JIT_INVALID_STATE);
            out[reg] = f ? (RegionReg){JIT_INVALID_VALUE, value, RT_FLOAT, false, RT_NONE, false}
                         : (RegionReg){value, JIT_INVALID_VALUE, RT_INT, false, RT_NONE, false};
        } else if(raw && rb->raw[reg] != RT_NONE) {
            const JitValueId header = region_load(rb, reg, TINYJIT_RAW_WORD0, RT_INT, JIT_INVALID_STATE);
            const JitValueId payload = region_load(rb, reg, TINYJIT_RAW_WORD1, rb->raw[reg], JIT_INVALID_STATE);
            out[reg] = (RegionReg){header, payload, RT_RAW, false, rb->raw[reg], false};
        } else if((raw || checked) && rb->loop && rb->vcarry[reg] != 0 && rb->vrec_count < TINYJIT_REGION_MAX_VIRTUALS) {
            /* A carried virtual object enters as the instance memory holds, not
             * fresh: its fields loaded (checked to be of the loop's class,
             * shape and field types) when the loop reads it, else unknown. */
            const unsigned plan_index = rb->vcarry[reg] - 1u;
            const TinyVirtualPlan* plan = &rb->data.vplans[plan_index];
            RegionVirtual v;
            memset(&v, 0, sizeof(v));
            v.plan = (uint8_t)plan_index;
            v.home = (int16_t)reg;
            v.opaque = !rb->vcarry_live[reg];
            v.fresh = rb->dummy;
            for(int i = 0; i < plan->nfields; i++) {
                const uint8_t type = rb->vcarry_ftype[reg][i];
                v.ftype[i] = type;
                if(v.opaque) {
                    v.field[i] = type == RT_FLOAT ? jit_builder_const_f64(rb->builder, 0.0) : rb->dummy;
                    continue;
                }
                const TinyRegionField field = {plan->type, plan->slots[i], plan->shape, tinypy_current_vm->type_version};
                const int index = region_field_index(rb, &field);
                if(index < 0) {
                    rb->overflow = true;
                    v.field[i] = rb->dummy;
                    continue;
                }
                v.field[i] = region_emit_load_field(rb, reg, index, type, false); /* fails: resume at the entry */
            }
            const int rec = rb->vrec_count++;
            rb->vrec[rec] = v;
            out[reg] = (RegionReg){(JitValueId)rec, JIT_INVALID_VALUE, RT_VOBJ, false, RT_NONE, false};
        }
    }
    /* The range loop's state, wherever the loop is entered. */
    if(rb->range_reg >= 0 && checked) region_range_entry(rb, out);
    if(raw) return; /* the preheader */
    /* A side entry flowing into an inner loop also loads what that loop reads
     * before writing, unless written on the way: its header phis (or the
     * values it reads) then come in registers instead of from memory. */
    const int t = region_block_of(rb, pc);
    int h = t;
    while(h >= 0 && h < rb->block_count && !rb->inner_header[h]) h++;
    if(t < 0 || h <= 0 || h >= rb->block_count) return;
    for(unsigned reg = 0; reg < nstate; reg++) {
        if(out[reg].type != RT_NONE || rb->entry_type[reg] == RT_NONE || rb->excluded[reg] ||
           rb->inner_excluded[reg] || !rset_test(rb->inner_live[h], reg))
            continue;
        bool written_before = false;
        for(int b = t; b < h && !written_before; b++) written_before = rset_test(rb->block_def[b], reg);
        if(written_before) continue;
        const bool f = rb->entry_type[reg] == RT_FLOAT;
        const JitValueId value = region_load(rb, reg, (uint32_t)(f ? tp_float : tp_int), rb->entry_type[reg],
                                             JIT_INVALID_STATE);
        out[reg] = f ? (RegionReg){JIT_INVALID_VALUE, value, RT_FLOAT, false, RT_NONE, false}
                     : (RegionReg){value, JIT_INVALID_VALUE, RT_INT, false, RT_NONE, false};
    }
}

/* The checks hoisted to an entry at `pc` (nothing is pending there: a failed
 * one resumes the interpreter at the entry), then on to its target. */
static void region_entry_checks(RegionBuild* rb, JitBlockId block, int pc, JitBlockId target) {
    jit_builder_set_block(rb->builder, block);
    jit_builder_set_source(rb->builder, pc, -1);
    if(rb->entry_version) region_load(rb, 0, TINYJIT_VERSION_CHECK, RT_INT, JIT_INVALID_STATE);
    for(int i = 0; i < rb->entry_method_count; i++) {
        JitImmediate site = {.u32 = (uint32_t)rb->entry_method_pc[i]};
        const JitInstId check = jit_builder_emit(rb->builder, JIT_OP_CHECK_METHOD, jit_type_unknown(JIT_TYPE_VOID),
                                                 NULL, 0, site, region_operand_reg(rb, rb->entry_method_reg[i]));
        jit_region_inst(rb->region, check)->resume_state = JIT_INVALID_STATE;
    }
    for(int i = 0; i < rb->entry_object_count; i++) {
        /* LOAD_FIELD of no type and no result: only its object checks. */
        const unsigned reg = rb->entry_object_reg[i], nregs = (unsigned)rb->code->nregs;
        JitImmediate slot = {.u64 = (uint64_t)(uint32_t)rb->entry_object_field[i]};
        const JitInstId check = jit_builder_emit(rb->builder, JIT_OP_LOAD_FIELD, jit_type_unknown(JIT_TYPE_VOID), NULL, 0,
                                                 slot, region_is_global(rb, reg) ? 0x100u | (reg - nregs) : reg);
        jit_region_inst(rb->region, check)->resume_state = JIT_INVALID_STATE;
    }
    for(int i = 0; i < rb->entry_item_count; i++) {
        JitImmediate type = {.u32 = (uint32_t)rb->entry_item_type[i]};
        const JitInstId check = jit_builder_emit(rb->builder, JIT_OP_CHECK_TYPE, jit_type_unknown(JIT_TYPE_VOID), NULL,
                                                 0, type, region_operand_reg(rb, rb->entry_item_reg[i]));
        jit_region_inst(rb->region, check)->resume_state = JIT_INVALID_STATE;
    }
    jit_builder_jump(rb->builder, target);
}

/* The one block (by a forward edge) reaching block `b`, or -1: none, several,
 * a side entry, or a loop header (backedges arrive later). */
static int region_single_pred(const RegionBuild* rb, int b) {
    if(b == 0 || rb->inner_header[b]) return -1;
    const int start = rb->blocks[b].start;
    for(int k = 0; k < rb->side_count; k++)
        if(rb->side_pc[k] == start) return -1;
    int pred = -1;
    for(int p = 0; p < b; p++) {
        const RegionBlock* blk = &rb->blocks[p];
        for(int slot = 0; slot < (blk->term == TERM_BRANCH ? 2 : 1); slot++) {
            if(blk->succ[slot] != start) continue;
            if(pred >= 0) return -1;
            pred = p;
        }
    }
    return pred;
}

/* One attempt over [first, last). On failure rb->cut / rb->conflict say how to retry. */
static bool region_build_once(RegionBuild* rb, TinyJitIsland* island) {
    region_reset(rb);
    if(!region_find_blocks(rb)) {
        jit_trace(NULL, "region pc=%d..%d: unsupported block structure", rb->first, rb->last);
        return false;
    }
    rb->global_count = 0;
    memset(&rb->data, 0, sizeof(rb->data));
    for(int pc = rb->first; pc < rb->last; pc += instruction_width(rb->code, pc)) {
        if(!rb->member[pc - rb->first] || !is_region_global(RBC_OP(c11__getitem(RegBytecode, &rb->code->code, pc))))
            continue;
        if(region_global_add(rb, pc) < 0) {
            rb->cut = pc;
            jit_trace(NULL, "region pc=%d..%d: too many module globals", rb->first, rb->last);
            return false;
        }
    }
    /* Inlined calls and operators: windows wholly inside the region. The global
     * functions and classes they use are checked on entry, so the region must
     * not write them. */
    rb->inline_frame = 0;
    rb->inlined_calls = 0;
    rb->vrec_count = 0;
    rb->virtuals_made = rb->virtuals_built = rb->virtuals_carried = 0;
    rb->overflow = false;
    /* Carried objects' plans first: the header and entries need them before the body. */
    for(unsigned reg = 0; reg < TINYJIT_REGION_STATE; reg++) {
        if(rb->vcarry[reg] == 0) continue;
        int index = -1;
        py_TypeInfo* ti = tinypy_typeinfo(rb->vcarry_type[reg]);
        if(rb->vcarry_type[reg] == tp_list || rb->vcarry_type[reg] == tp_tuple) {
            index = region_seq_plan(rb, rb->vcarry_type[reg], rb->vcarry_count[reg]);
        } else if(ti->cached_init.type == tp_function) {
            const Function* init = py_touserdata(&ti->cached_init);
            const RegCode* rc = init->decl->regcode;
            const JitEaVirtual* cplan = rc != NULL && rc->jit_code != NULL ? ((const TinyJitCode*)rc->jit_code)->constructor
                                                                           : NULL;
            if(cplan != NULL && cplan->type == rb->vcarry_type[reg]) index = region_vplan(rb, rb->vcarry_type[reg], cplan);
        }
        rb->vcarry[reg] = index < 0 ? 0 : (uint8_t)(index + 1);
    }
    rb->window_start = rb->window_call = -1;
    memset(rb->call_of, 0xFF, sizeof(rb->call_of));
    memset(rb->call_decl, 0, sizeof(rb->call_decl));
    rb->no_python = true;
    rb->entry_version = false;
    rb->entry_method_count = 0;
    rb->entry_item_count = 0;
    rb->entry_object_count = 0;
    for(int pc = rb->first; pc < rb->last; pc += instruction_width(rb->code, pc)) {
        RegionCallPlan plan;
        const RegOpcode op = RBC_OP(c11__getitem(RegBytecode, &rb->code->code, pc));
        if(!rb->member[pc - rb->first] || (!is_region_call(op) && !is_region_dunder_site(op)) ||
           !region_call_plan(rb->code, rb->source, rb->kind, rb->ea, pc, &plan) || plan.start < rb->first)
            continue;
        bool whole = true;
        for(int p = plan.start; p <= pc && whole; p++) whole = rb->member[p - rb->first];
        if(!whole) continue;
        /* A construction may run __init__ in the interpreter (CONSTRUCT). */
        if(plan.kind == CALL_CONSTRUCT || plan.init != NULL) rb->no_python = false;
        rb->call_of[plan.start - rb->first] = (int16_t)pc;
        rb->call_decl[plan.start - rb->first] = rb->call_decl[pc - rb->first] = plan.decl;
        if(plan.callee != NULL && (uint32_t)plan.callee->nregs > rb->inline_frame)
            rb->inline_frame = (uint32_t)plan.callee->nregs;
        /* A construction may skip running __init__ (virtual objects): checked like a call. */
        if(plan.init != NULL && plan.init->regcode != NULL && (uint32_t)plan.init->regcode->nregs > rb->inline_frame)
            rb->inline_frame = (uint32_t)plan.init->regcode->nregs;
        if(plan.kind == CALL_FUNCTION || plan.kind == CALL_CONSTRUCT) {
            const int k = region_global_slot(rb, plan.start);
            if(k < 0) return false;
            if(plan.kind == CALL_FUNCTION) rb->data.globals[k].decl = plan.decl;
            else rb->data.globals[k].klass = plan.klass;
        }
        if(plan.class_name != 0) {
            const int k = region_global_add_name(rb, plan.class_name, plan.class_dict, false);
            if(k < 0) {
                rb->cut = plan.start;
                return false;
            }
            rb->data.globals[k].klass = plan.klass;
        }
    }
    for(int pc = rb->first; pc < rb->last; pc += instruction_width(rb->code, pc)) {
        const RegBytecode word = c11__getitem(RegBytecode, &rb->code->code, pc);
        if(!rb->member[pc - rb->first] || RBC_OP(word) != RBC_STORE_GLOBAL) continue;
        const int k = region_global_slot(rb, pc);
        if(k >= 0 && (rb->data.globals[k].decl != NULL || rb->data.globals[k].klass != 0)) {
            rb->cut = pc;            jit_trace(NULL, "region pc=%d..%d: writes an inlined global function", rb->first, rb->last);
            return false;
        }
    }
    rb->nstate = (unsigned)rb->code->nregs + (unsigned)rb->global_count;
    region_header_liveness(rb);
    rb->flag_slot = (int)rb->nstate++; /* the "iterated" flag (RegionBuild::lazy); unused unless hoisted */
    if(region_range_fits(rb)) {
        const RegBytecode head = c11__getitem(RegBytecode, &rb->code->code, rb->first);
        rb->range_reg = (int)RBC_A(head);
        const RegOpcode head_op = RBC_OP(head);
        rb->range_kind = head_op == RBC_FOR_LIST || head_op == RBC_FOR_UNPACK ? RANGE_ITER_LIST
                         : head_op == RBC_FOR_TUPLE ? RANGE_ITER_TUPLE
                         : head_op == RBC_FOR_RANGE ? RANGE_ITER_RANGE
                         : region_dict_items_unpack(rb->code, rb->first) ? RANGE_ITER_ITEMS
                                                                         : RANGE_ITER_DICT;
        rb->range_storage = 0;
        const py_Frame* frame = tinyjit_compile_frame;
        if(head_op == RBC_FOR_UNPACK && profile_list_iterator(rb->code, rb->first, &rb->range_storage)) {
            /* storage from the profile */
        } else if(rb->range_kind == RANGE_ITER_LIST && frame != NULL && frame->co == rb->source &&
           frame->locals != NULL && !frame->is_locals_special &&
           frame->locals[rb->range_reg].type == tp_list_iterator) {
            PyObject* iterator = frame->locals[rb->range_reg]._obj;
            if(iterator->slots == 1 && PyObject__slots(iterator)[0].type == tp_list)
                rb->range_storage = list_storage_flags(PyObject__slots(iterator));
        }
        rb->range_item_dead = region_iter_target_dead(rb);
        rb->range_base = rb->nstate;
        rb->nstate += TINYJIT_RANGE_STATES;
    }
    region_choose_hoists(rb);
    if(rb->range_reg >= 0 && rb->loop_side_entries > 0) {
        /* Holes inside the loop: every way back in would reload the iterator
         * (a division for the count); stepping it in memory is cheaper. */
        rb->range_reg = -1;
        rb->range_off = true;
        rb->nstate -= TINYJIT_RANGE_STATES;
        region_choose_hoists(rb);
    }
    JitRegion region;
    jit_region_init(&region, JIT_REGION_FUNCTION, rb->code, rb->first, rb->loop ? rb->first : -1);
    jit_region_enable_scratch(&region);
    JitBuilder builder;
    rb->region = &region;
    rb->builder = &builder;
    const unsigned nstate = rb->nstate;
    const uint32_t frequency = rb->loop ? TINYJIT_REGION_LOOP_FREQUENCY : 1u;
    const JitBlockId preheader = region_new_block(rb, -1, 1u);
    region.entry_block = preheader;
    /* Checks hoisted out of the body (filled in last), between each entry and
     * its target: the phis see them as the entry (same source). */
    rb->entry_check = region_new_block(rb, -1, 1u);
    for(int b = 0; b < rb->block_count; b++)
        rb->blocks[b].mir = rb->blocks[b].tail = region_new_block(rb, b, region_frequency(rb, b));
    for(int k = 0; k < rb->side_count; k++) {
        const int target = region_block_of(rb, rb->side_pc[k]);
        const uint32_t side_frequency = target >= 0 ? region_frequency(rb, target) : frequency;
        rb->side_mir[k] = region_new_block(rb, -3 - k, side_frequency);
        jit_region_block(&region, rb->side_mir[k])->flags |= JIT_BLOCK_ENTRY;
        rb->side_check[k] = region_new_block(rb, -3 - k, side_frequency);
    }
    if(rb->loop) jit_region_block(&region, rb->blocks[0].mir)->flags |= JIT_BLOCK_LOOP_HEADER;
    for(int b = 1; b < rb->block_count; b++)
        if(rb->inner_header[b]) jit_region_block(&region, rb->blocks[b].mir)->flags |= JIT_BLOCK_LOOP_HEADER;
    jit_builder_init(&builder, &region, preheader);
    jit_builder_set_source(&builder, rb->first, -1);
    rb->dummy = jit_builder_const_i64(&builder, 0);
    rb->header_word[RT_NONE] = rb->dummy;
    rb->header_word[RT_INT] = jit_builder_const_i64(&builder, scalar_header_word(tp_int));
    rb->header_word[RT_FLOAT] = jit_builder_const_i64(&builder, scalar_header_word(tp_float));
    rb->header_word[RT_BOOL] = jit_builder_const_i64(&builder, scalar_header_word(tp_bool));
    rb->one = jit_builder_const_i64(&builder, 1);
    region_global_slots(rb, rb->first);
    region_entry_state(rb, rb->pre, rb->first, true, true);
    jit_builder_jump(&builder, rb->entry_check);
    bool ok = true, range_applied = false;
    for(int k = 0; k < rb->side_count && ok; k++) {
        rb->side_out[k] = FrontendArena__alloc(&rb->scratch, sizeof(RegionReg) * nstate);
        if(rb->side_out[k] == NULL) {
            ok = false;
            break;
        }
        jit_builder_set_block(&builder, rb->side_mir[k]);
        const int target = region_block_of(rb, rb->side_pc[k]);
        region_global_slots(rb, rb->side_pc[k]);
        region_entry_state(rb, rb->side_out[k], rb->side_pc[k], false, rb->in_loop[target]);
        jit_builder_jump(&builder, rb->side_check[k]);
    }
    for(int b = 0; b < rb->block_count && ok; b++) {
        RegionBlock* blk = &rb->blocks[b];
        jit_builder_set_block(&builder, blk->mir);
        jit_builder_set_source(&builder, blk->start, -1);
        rb->body_store = rb->loop && rb->in_loop[b];
        /* A dict probe stays known in blocks only its own block reaches. */
        if(rb->dict_cache.valid && region_single_pred(rb, b) != rb->dict_cache_block) rb->dict_cache.valid = false;
        rb->dict_cache_block = rb->cur_block = b;
        if(b == 0) {
            memcpy(rb->st, rb->pre, sizeof(RegionReg) * nstate);
            const uint32_t capacity = (uint32_t)(2 * rb->block_count + 2);
            for(unsigned reg = 0; rb->loop && reg < nstate; reg++) {
                if(region_hoist_phi(rb, reg)) {
                    const JitValueId phi = region_phi(rb, 0, reg, PHI_VALUE, rb->hoist[reg], capacity);
                    const bool pending = rb->written[reg]; /* unwritten registers match memory */
                    rb->st[reg] = rb->hoist[reg] == RT_FLOAT
                                      ? (RegionReg){JIT_INVALID_VALUE, phi, RT_FLOAT, pending, RT_NONE, false}
                                      : (RegionReg){phi, JIT_INVALID_VALUE, RT_INT, pending, RT_NONE, false};
                    rb->st[reg].carried = rb->lazy[reg];
                } else if(rb->raw[reg] != RT_NONE) {
                    const JitValueId header = region_phi(rb, 0, reg, PHI_RAW_HEADER, RT_INT, capacity);
                    const JitValueId payload = region_phi(rb, 0, reg, PHI_RAW_PAYLOAD, rb->raw[reg], capacity);
                    rb->st[reg] = (RegionReg){header, payload, RT_RAW, true, rb->raw[reg], false};
                } else if(rb->vcarry[reg] != 0 && rb->pre[reg].type == RT_VOBJ &&
                          rb->vrec_count < TINYJIT_REGION_MAX_VIRTUALS) {
                    /* A carried virtual object: its fields and freshness are phis. */
                    const RegionVirtual* entry = &rb->vrec[rb->pre[reg].ival];
                    RegionVirtual v = *entry;
                    const TinyVirtualPlan* plan = &rb->data.vplans[v.plan];
                    for(int i = 0; i < plan->nfields; i++)
                        v.field[i] = region_phi(rb, 0, reg, (uint8_t)(PHI_FIELD0 + i), v.ftype[i], capacity);
                    v.fresh = region_phi(rb, 0, reg, PHI_FRESH, RT_INT, capacity);
                    const int rec = rb->vrec_count++;
                    rb->vrec[rec] = v;
                    rb->st[reg] = (RegionReg){(JitValueId)rec, JIT_INVALID_VALUE, RT_VOBJ, true, RT_NONE, false};
                    rb->virtuals_carried++;
                }
            }
        } else if(rb->inner_header[b]) {
            if(!region_enter_inner(rb, b)) {
                ok = false;
                break;
            }
        } else {
            region_merge(rb, b, 0, NULL);
        }
        if(rb->range_reg >= 0 && blk->start == rb->first + 1) {
            /* Only the header reaches it (region_range_fits): apply its iteration. */
            if(rb->range_cur == JIT_INVALID_VALUE) {
                rb->range_off = true;
                rb->retry = true;
                ok = false;
                break;
            }
            region_range_body(rb);
            range_applied = true;
        }
        blk->term = TERM_FALL;
        blk->succ[0] = blk->end;
        blk->succ[1] = -1;
        blk->branch_pc = blk->end - 1;
        for(int pc = blk->start; pc < blk->end; pc += instruction_width(rb->code, pc)) {
            const int result = region_instruction(rb, blk, pc);
            if(result < 0) {
                rb->cut = pc;
                ok = false;
                break;
            }
            if(result > 0) {
                blk->branch_pc = pc;
                break;
            }
            blk->branch_pc = pc;
        }
        if(ok && rb->window_start >= 0) {
            /* A call window never spans blocks (no branch targets inside). */
            rb->cut = rb->window_start;
            rb->window_start = rb->window_call = -1;
            ok = false;
        }
        if(!ok) break;
        blk->tail = builder.block; /* where the block's code ended */
        if(rb->flag_slot >= 0 && rb->hoist[rb->flag_slot] != RT_NONE) {
            /* A backedge from here: the loop has iterated (states built above
             * keep the header's value: before the first body block's writes a
             * carried local is still unreal). */
            for(int slot = 0; slot < (blk->term == TERM_BRANCH ? 2 : 1); slot++)
                if(blk->succ[slot] == rb->first)
                    rb->st[rb->flag_slot] = (RegionReg){rb->one, JIT_INVALID_VALUE, RT_INT, true, RT_NONE, false};
        }
        blk->out = FrontendArena__alloc(&rb->scratch, sizeof(RegionReg) * nstate);
        if(blk->out == NULL) {
            ok = false;
            break;
        }
        memcpy(blk->out, rb->st, sizeof(RegionReg) * nstate);
    }
    /* Every value a backedge brings to a header phi must have the expected type. */
    for(int b = 0; ok && b < rb->block_count; b++) {
        const RegionBlock* blk = &rb->blocks[b];
        for(int slot = 0; slot < (blk->term == TERM_BRANCH ? 2 : 1); slot++) {
            if(blk->succ[slot] != rb->first) continue;
            for(unsigned reg = 0; reg < nstate; reg++) {
                const RegionReg* r = &blk->out[reg];
                bool fits = true;
                if(region_hoist_phi(rb, reg))
                    fits = r->type == rb->hoist[reg] && region_value(r) != JIT_INVALID_VALUE;
                else if(rb->raw[reg] != RT_NONE)
                    fits = (r->type == RT_RAW && r->raw == rb->raw[reg]) ||
                           (r->type == rb->raw[reg] && region_value(r) != JIT_INVALID_VALUE);
                else if(rb->loop && rb->vcarry[reg] != 0)
                    fits = region_carry_fits(rb, blk->out, reg);
                if(!fits) {
                    rb->conflict = (int)reg;
                    ok = false;
                    break;
                }
            }
        }
    }
    if(ok && rb->range_reg >= 0 && !range_applied) {
        rb->range_off = true; /* no block applied the iteration: iterate in memory */
        rb->retry = true;
        ok = false;
    }
    /* Registers every backedge brings back as one numeric value that the
     * pre-pass could not type (results of inlined calls, copies of them):
     * build again with a typed header phi. Read before written in the loop,
     * they are checked on entry; otherwise carried raw. */
    if(ok && rb->loop) {
        uint8_t seen[TINYJIT_REGION_STATE];
        memset(seen, RT_NONE, sizeof(seen));
        for(int b = 0; b < rb->block_count; b++) {
            const RegionBlock* blk = &rb->blocks[b];
            for(int slot = 0; slot < (blk->term == TERM_BRANCH ? 2 : 1); slot++) {
                if(blk->succ[slot] != rb->first) continue;
                for(unsigned reg = 0; reg < nstate; reg++) {
                    const RegionReg* r = &blk->out[reg];
                    const uint8_t t = (r->type == RT_INT || r->type == RT_FLOAT || r->type == RT_BOOL) &&
                                              region_value(r) != JIT_INVALID_VALUE
                                          ? r->type
                                          : RT_CONFLICT;
                    seen[reg] = seen[reg] == RT_NONE || seen[reg] == t ? t : RT_CONFLICT;
                }
            }
        }
        for(unsigned reg = 0; reg < nstate; reg++) {
            const uint8_t t = seen[reg];
            if(t == RT_NONE || t == RT_CONFLICT || !region_survives(rb, reg) || rb->excluded[reg] ||
               region_alias(rb, reg) || region_is_range(rb, reg) || region_header_phi(rb, reg) ||
               rb->promote[reg] != RT_NONE || rb->hoist[reg] != RT_NONE)
                continue;
            const bool live = rset_test(rb->header_live, reg);
            if(live ? t == RT_BOOL : !rb->written[reg]) continue;
            rb->promote[reg] = t;
            rb->retry = true;
        }
    }
    /* Objects a backedge brings back virtual: carried by header phis instead of
     * being built every iteration (build again). */
    for(int b = 0; ok && rb->loop && b < rb->block_count; b++) {
        const RegionBlock* blk = &rb->blocks[b];
        for(int slot = 0; slot < (blk->term == TERM_BRANCH ? 2 : 1); slot++) {
            if(blk->succ[slot] != rb->first) continue;
            for(unsigned reg = 0; reg < nstate; reg++) {
                const RegionReg* r = &blk->out[reg];
                if(!r->pending || r->type != RT_VOBJ || rb->vcarry[reg] != 0 || rb->excluded[reg] ||
                   !region_survives(rb, reg) || region_header_phi(rb, reg))
                    continue;
                const RegionVirtual* v = &rb->vrec[r->ival];
                const TinyVirtualPlan* plan = &rb->data.vplans[v->plan];
                /* A list or tuple carried only when the loop does not read it
                 * before writing it (its items cannot be loaded on entry). */
                if(plan->shape == NULL && rset_test(rb->header_live, reg)) continue;
                bool numbers = true;
                for(int i = 0; i < plan->nfields; i++) numbers &= v->ftype[i] == RT_INT || v->ftype[i] == RT_FLOAT;
                if(!numbers) continue;
                rb->vcarry[reg] = (uint8_t)(v->plan + 1u);
                rb->vcarry_type[reg] = plan->type;
                rb->vcarry_count[reg] = plan->nfields;
                rb->vcarry_live[reg] = rset_test(rb->header_live, reg);
                memcpy(rb->vcarry_ftype[reg], v->ftype, sizeof(rb->vcarry_ftype[reg]));
                if(!region_carry_fits(rb, blk->out, reg)) {
                    rb->vcarry[reg] = 0;
                    continue;
                }
                rb->retry = true;
            }
        }
    }
    if(rb->retry) ok = false;
    if(ok && !region_check_inner_backedges(rb)) ok = false;
    for(int b = 0; ok && b < rb->block_count; b++) {
        RegionBlock* blk = &rb->blocks[b];
        const JitBlockId s0 = region_edge(rb, b, 0);
        const JitBlockId s1 = blk->term == TERM_BRANCH ? region_edge(rb, b, 1) : JIT_INVALID_BLOCK;
        jit_builder_set_block(&builder, blk->tail);
        jit_builder_set_source(&builder, blk->branch_pc, -1);
        if(blk->term == TERM_BRANCH) jit_builder_branch(&builder, blk->cond, s0, s1);
        else jit_builder_jump(&builder, s0);
    }
    if(ok) {
        region_entry_checks(rb, rb->entry_check, rb->first, rb->blocks[0].mir);
        for(int k = 0; k < rb->side_count; k++)
            region_entry_checks(rb, rb->side_check[k], rb->side_pc[k],
                                rb->blocks[region_block_of(rb, rb->side_pc[k])].mir);
    }
    if(ok && rb->overflow) {
        jit_trace(NULL, "region pc=%d..%d: an exit materializes too many virtual fields", rb->first, rb->last);
        ok = false;
    }
    if(ok) {
        /* Phi operands follow the final predecessor order (edge blocks included). */
        jit_region_rebuild_cfg(&region);
        c11__foreach(RegionPhi, &rb->phis, phi) {
            const JitBlock* block = jit_region_block(&region, rb->blocks[phi->block].mir);
            JitInst* inst = jit_region_inst(&region, phi->inst);
            if(block->predecessors.length == 0 || (uint32_t)block->predecessors.length > phi->capacity) {
                jit_trace(NULL, "region pc=%d: phi of r%u at block %d has %d predecessors (room for %u)", rb->first,
                          phi->reg, phi->block, block->predecessors.length, phi->capacity);
                ok = false;
                break;
            }
            JitValueId* operands = c11__at(JitValueId, &region.operands, inst->operands.offset);
            for(int i = 0; i < block->predecessors.length && ok; i++) {
                const JitBlockId pred = c11__getitem(JitBlockId, &block->predecessors, i);
                const int src = c11__getitem(int, &rb->mir_src, pred);
                const RegionReg* r = src == -1 ? &rb->pre[phi->reg]
                                     : src >= 0 ? &rb->blocks[src].out[phi->reg]
                                     : src <= -3 ? &rb->side_out[-3 - src][phi->reg] : NULL;
                JitValueId value;
                if(phi->part == PHI_JOIN_FRESH)
                    value = src < 0 || src >= 64 ? JIT_INVALID_VALUE
                            : ((phi->built >> src) & 1u) ? rb->dummy : rb->one;
                else
                    value = r == NULL ? JIT_INVALID_VALUE : region_phi_input(rb, phi, r);
                if(value == JIT_INVALID_VALUE) {
                    jit_trace(NULL, "region pc=%d: phi of r%u at block %d has no input from %d", rb->first, phi->reg,
                              phi->block, src);
                    ok = false;
                } else {
                    operands[i] = value;
                }
            }
            inst->operands.count = (uint32_t)block->predecessors.length;
        }
        c11__foreach(CalleePhi, &rb->callee_phis, phi) {
            const JitBlock* block = jit_region_block(&region, phi->join);
            JitInst* inst = jit_region_inst(&region, phi->inst);
            if(!ok || block->predecessors.length != phi->count) {
                ok = false;
                break;
            }
            JitValueId* operands = c11__at(JitValueId, &region.operands, inst->operands.offset);
            for(int i = 0; i < phi->count; i++) {
                const JitBlockId pred = c11__getitem(JitBlockId, &block->predecessors, i);
                operands[i] = JIT_INVALID_VALUE;
                for(int k = 0; k < phi->count; k++)
                    if(phi->from[k] == pred) operands[i] = phi->value[k];
                if(operands[i] == JIT_INVALID_VALUE) ok = false;
            }
        }
    }
    bool built = false;
    if(ok) {
        char reason[256];
        built = optimize_mir(&region, reason, sizeof(reason));
        if(built) exit_offsets_extend(&region, rb->arena, &rb->exit_offset);
        if(!built) jit_trace(NULL, "region pc=%d optimization failed: %s", rb->first, reason);
    }
    if(built) {
        JitBackendError error;
        built = lower_mir(&region, &island->lir, &error);
        if(!built) jit_trace(NULL, "region pc=%d lowering failed: %s", rb->first, error.message);
    }
    jit_region_destroy(&region);
    rb->region = NULL;
    rb->builder = NULL;
    return built;
}

/*
 * Build the region starting at `first`, retrying shorter when the builder
 * stops at an instruction and without a hoisted or carried register whose
 * loop type was inconsistent. *last receives the final end on success.
 */
static bool build_region(TinyJitIsland* island, const RegCode* code, const CodeObject* source,
                         const bool* entry, const uint8_t* kind, const JitEaResult* ea,
                         const bool* member, bool holes, int first, int* last) {
    FrontendArena build_arena = {0};
    RegionBuild* rb = FrontendArena__calloc(&build_arena, 1, sizeof(*rb));
    if(rb == NULL) return false;
    rb->code = code;
    rb->arena = island->arena;
    rb->source = source;
    rb->entry = entry;
    rb->kind = kind;
    rb->ea = ea;
    rb->first = first;
    rb->last = *last;
    memcpy(rb->member, member, sizeof(rb->member));
    c11_vector__ctor(&rb->phis, sizeof(RegionPhi));
    c11_vector__ctor(&rb->callee_phis, sizeof(CalleePhi));
    c11_vector__ctor(&rb->mir_src, sizeof(int));
    c11_vector__ctor(&rb->exit_regs, sizeof(uint32_t));
    c11_vector__ctor(&rb->exit_offset, sizeof(uint32_t));
    bool built = false;
    for(int attempt = 0; attempt < 16 && rb->last > first; attempt++) {
        memset(&island->lir, 0, sizeof(island->lir));
        if(region_build_once(rb, island)) {
            built = true;
            break;
        }
        jit_lir_destroy(&island->lir);
        memset(&island->lir, 0, sizeof(island->lir));
        jit_trace(NULL, "region pc=%d..%d attempt %d failed (cut=%d conflict=%d inner conflict=%d)", first,
                  rb->last, attempt, rb->cut, rb->conflict, rb->inner_conflict);
        if(rb->retry) {
            rb->retry = false; /* objects to carry across iterations were found */
        } else if(rb->conflict >= 0) {
            rb->excluded[rb->conflict] = true;
            rb->vcarry[rb->conflict] = 0;
        } else if(rb->inner_conflict >= 0 && !rb->inner_excluded[rb->inner_conflict]) {
            rb->inner_excluded[rb->inner_conflict] = true;
        } else if(rb->cut > first) {
            rb->last = region_constrain(code, first, rb->cut, rb->member);
        } else {
            break;
        }
    }
    /* Leaving and re-entering a region around holes only pays off when the
     * loop carries values in registers; otherwise islands do the same work. */
    if(built && holes && rb->side_count > 0 && rb->hoisted + rb->carried == 0) {
        jit_lir_destroy(&island->lir);
        memset(&island->lir, 0, sizeof(island->lir));
        built = false;
    }
    bool stored = false;
    if(built) {
        const int span = rb->last - first;
        island->first_pc = first;
        island->last_pc = rb->last;
        island->deferred_writes = rb->deferred;
        island->virtual_objects = rb->virtuals_made;
        island->member = FrontendArena__alloc(island->arena, (size_t)span);
        island->entry_pcs = FrontendArena__alloc(island->arena, sizeof(int) * (size_t)(rb->side_count > 0 ? rb->side_count : 1));
        island->entry_blocks = FrontendArena__alloc(island->arena, sizeof(uint32_t) * (size_t)(rb->side_count > 0 ? rb->side_count : 1));
        if(island->member != NULL && island->entry_pcs != NULL && island->entry_blocks != NULL) {
            for(int i = 0; i < span; i++) island->member[i] = rb->member[i] ? 1u : 0u;
            for(int k = 0; k < rb->side_count; k++) {
                island->entry_pcs[k] = rb->side_pc[k];
                island->entry_blocks[k] = rb->side_mir[k];
            }
            island->entry_count = (uint32_t)rb->side_count;
            island->region = FrontendArena__alloc(island->arena, sizeof(TinyRegionData));
            if(island->region != NULL) *island->region = rb->data;
            if(rb->inline_frame != 0) {
                /* The callees the emitter checks and keeps alive (by window start and CALL PC). */
                island->inline_decls = FrontendArena__calloc(island->arena, (size_t)span, sizeof(*island->inline_decls));
                if(island->inline_decls != NULL)
                    for(int i = 0; i < span; i++) island->inline_decls[i] = rb->call_decl[i];
            }
            island->exit_regs = (uint32_t*)rb->exit_regs.data;
            island->exit_offset = (uint32_t*)rb->exit_offset.data;
            c11_vector__ctor(&rb->exit_regs, sizeof(uint32_t));
            c11_vector__ctor(&rb->exit_offset, sizeof(uint32_t));
            if(jit_trace_enabled()) {
                int inner = 0;
                for(int b = 1; b < rb->block_count; b++) inner += rb->inner_header[b] ? 1 : 0;
                jit_trace(NULL, "region pc=%d..%d: %d blocks%s, %d inner loops, %d side entries, %u hoisted checks, "
                                "%u carried raw, %u deferred writes, %d module globals, %u inlined calls, "
                                "%u virtual objects (%u builds, %u carried)%s",
                          first, rb->last, rb->block_count, rb->loop ? " (loop)" : "", inner, rb->side_count,
                          rb->hoisted, rb->carried, rb->deferred, rb->global_count, rb->inlined_calls,
                          rb->virtuals_made, rb->virtuals_built, rb->virtuals_carried,
                          rb->range_reg >= 0 ? ", range in registers" : "");
            }
            *last = rb->last;
            stored = true;
        }
    }
    region_reset(rb);
    FrontendArena__destroy(&rb->scratch);
    FrontendArena__destroy(&build_arena);
    if(stored && allocate_island_lir(island, first)) {
        if(jit_trace_enabled() && getenv("TINYPY_JIT_TRACE_LIR") != NULL) jit_lir_dump(&island->lir, NULL, NULL);
        return true;
    }
    jit_lir_destroy(&island->lir);
    FrontendArena* arena = island->arena;
    memset(island, 0, sizeof(*island));
    island->arena = arena;
    return false;
}

static void free_lir_islands(TinyJitIsland* islands, int count) {
    if(islands == NULL) return;
    for(int i = 0; i < count; i++) {
        jit_lir_destroy(&islands[i].lir);
    }
}

/* Block starts: PC 0, every branch target and every profiled loop header. */
static bool native_entry_points(const RegCode* code, bool* entry) {
    entry[0] = true;
    for(int pc = 0; pc < code->code.length; ++pc) {
        const RegBytecode word = c11__getitem(RegBytecode, &code->code, pc);
        const RegOpcode op = RBC_OP(word);
        int target = -1;
        switch(op) {
            case RBC_JUMP:
            case RBC_JUMP_IF_FALSE: case RBC_JUMP_IF_TRUE:
            case RBC_JUMP_IF_TRUE_OR_POP: case RBC_JUMP_IF_FALSE_OR_POP:
            case RBC_FOR_ITER: case RBC_FOR_RANGE:
                target = pc + RBC_SBX(word);
                break;
            case RBC_CMP_BRANCH: case RBC_CMP_I8_BRANCH: {
                if(pc + 1 >= code->code.length) return false;
                const RegBytecode ext = c11__getitem(RegBytecode, &code->code, pc + 1);
                if(RBC_OP(ext) != RBC_SUPER_DATA) return false;
                target = pc + 1 + RBC_SBX(ext);
                int other = pc + 2 + RBC_A(ext);
                if(other < 0 || other >= code->code.length) return false;
                entry[other] = true;
                pc++; /* skip the payload word */
                break;
            }
            default: break;
        }
        if(target != -1) {
            if(target < 0 || target >= code->code.length) return false;
            entry[target] = true;
        }
    }
    c11__foreach(RegLoopProfile, &code->loop_profiles, loop) {
        if(loop->header_pc < 0 || loop->header_pc >= code->code.length) return false;
        entry[loop->header_pc] = true;
    }
    return true;
}

static uint32_t lir_instruction_count(const JitLirFunction* lir) {
    uint32_t count = 0;
    c11__foreach(JitLirBlock, &lir->blocks, block) count += (uint32_t)block->insts.length;
    return count;
}

/* A multi-block region starting at `first`, if one is worth building there. */
static bool try_region(TinyJitIsland* island, const RegCode* code, const CodeObject* source,
                       const bool* entry, const uint8_t* kind, const JitEaResult* ea,
                       const uint8_t* loop_targets, int first, int* last) {
    bool useful = false;
    bool member[TINYJIT_REGION_MAX_CODE];
    if(loop_targets == NULL) return false;
    *last = region_form(code, source, kind, ea, loop_targets, first, true, member, &useful);
    bool holes = false;
    for(int pc = first; pc < *last; pc++) holes |= !member[pc - first];
    if(useful && *last > first && build_region(island, code, source, entry, kind, ea, member, holes, first, last))
        return true;
    if(!holes) return false;
    /* The same region without holes. */
    *last = region_form(code, source, kind, ea, loop_targets, first, false, member, &useful);
    jit_trace(NULL, "region pc=%d..%d without holes: useful=%d", first, *last, (int)useful);
    return useful && *last > first &&
           build_region(island, code, source, entry, kind, ea, member, false, first, last);
}

static bool add_region_effect_islands(TinyJitIsland* islands, int parent_index, int* count,
                                      const RegCode* code, const CodeObject* source, const bool* entry, const uint8_t* kind,
                                      const JitEaResult* ea, uint32_t* max_stack, uint32_t* colored,
                                      uint32_t* spilled, uint32_t* lir_instructions) {
    const TinyJitIsland* parent = &islands[parent_index];
    if(parent->member == NULL) return true;
    for(int pc = parent->first_pc + 1; pc < parent->last_pc; pc++) {
        if(parent->member[pc - parent->first_pc] || !island_effect_site(code, kind, ea, pc)) continue;
        TinyJitIsland* island = &islands[*count];
        if(!build_lir_island(island, code, source, entry, kind, ea, pc, pc + 1, false)) return false;
        island->hole_island = true;
        *max_stack = *max_stack > island->lir.local_stack_size ? *max_stack : island->lir.local_stack_size;
        *colored += island->physical_vregs;
        *spilled += island->stats.spilled_vregs;
        *lir_instructions += lir_instruction_count(&island->lir);
        (*count)++;
    }
    return true;
}

static bool prepare_lir_islands(const RegCode* code, const CodeObject* source,
                                const bool* entry, const uint8_t* kind,
                                const JitEaResult* ea, TinyJitIsland** result,
                                int* island_count, uint32_t* max_stack,
                                uint32_t* colored, uint32_t* spilled,
                                uint32_t* lir_instructions, FrontendArena* arena) {
    const int length = code->code.length;
    TinyJitIsland* islands = FrontendArena__calloc(arena, (size_t)length, sizeof(*islands));
    if(islands == NULL) return false;
    for(int i = 0; i < length; i++) islands[i].arena = arena;
    uint8_t* loop_targets = region_loop_targets(code, arena);
    int count = 0;
    int floor = 0;
    for(int pc = 0; pc < length;) {
        RegOpcode op = RBC_OP(c11__getitem(RegBytecode, &code->code, pc));
        int region_last;
        /* Range/list/tuple/dict loops can become loop regions headed by their FOR
         * instruction, while loops (and joins) by the compare-branch starting their block. */
        const bool loop_head = op == RBC_FOR_ITER || op == RBC_FOR_RANGE || op == RBC_CMP_BRANCH ||
                               op == RBC_CMP_I8_BRANCH || op == RBC_FOR_LIST || op == RBC_FOR_TUPLE ||
                               op == RBC_FOR_DICT || op == RBC_FOR_DICT_UNPACK || op == RBC_FOR_UNPACK;
        if(loop_head && entry[pc] &&
           (kind[pc] == TINYJIT_SITE_NATIVE || kind[pc] == TINYJIT_SITE_HELPER) &&
           try_region(&islands[count], code, source, entry, kind, ea, loop_targets, pc, &region_last)) {
            TinyJitIsland* island = &islands[count++];
            *max_stack = *max_stack > island->lir.local_stack_size ? *max_stack : island->lir.local_stack_size;
            *colored += island->physical_vregs;
            *spilled += island->stats.spilled_vregs;
            *lir_instructions += lir_instruction_count(&island->lir);
            if(!add_region_effect_islands(islands, count - 1, &count, code, source, entry, kind, ea,
                                          max_stack, colored, spilled, lir_instructions)) {
                free_lir_islands(islands, count + 1);
                return false;
            }
            pc = region_last;
            floor = region_last;
            continue;
        }
        if(op == RBC_CMP_BRANCH || op == RBC_CMP_I8_BRANCH) {
            pc += 2; /* never treat the payload word as an instruction */
            continue;
        }
        if(island_effect_site(code, kind, ea, pc)) {
            TinyJitIsland* island = &islands[count];
            if((op == RBC_LOAD_ATTR_BRANCH_IC || op == RBC_LOAD_SUBSCR_BRANCH) &&
               pc + 1 < code->code.length && !entry[pc + 1]) {
                const RegBytecode branch = c11__getitem(RegBytecode, &code->code, pc + 1);
                const RegOpcode branch_op = RBC_OP(branch);
                if((branch_op == RBC_JUMP_IF_TRUE || branch_op == RBC_JUMP_IF_FALSE) &&
                   RBC_A(branch) == RBC_A(c11__getitem(RegBytecode, &code->code, pc))) {
                    if(!build_truth_island(island, code, pc)) {
                        free_lir_islands(islands, count + 1);
                        return false;
                    }
                    *max_stack = *max_stack > island->lir.local_stack_size
                                     ? *max_stack : island->lir.local_stack_size;
                    *colored += island->physical_vregs;
                    *spilled += island->stats.spilled_vregs;
                    *lir_instructions += lir_instruction_count(&island->lir);
                    count++;
                    pc += 2;
                    floor = pc;
                    continue;
                }
            }
            int last = pc + 1;
            bool floating = false;
            if((op == RBC_LOAD_GLOBAL || op == RBC_LOAD_GLOBAL_IC ||
                op == RBC_LOAD_NONLOCAL || op == RBC_LOAD_NONLOCAL_IC) &&
               global_update_end(code, pc) == pc + 2 && !entry[pc + 1] &&
               kind[pc + 1] == TINYJIT_SITE_ISLAND)
                last++;
            /* The interpreter no longer rewrites cached loads into their fused
             * forms: RegCode::fusion says which ones may group with the next. */
            const uint8_t fusion = code->fusion != NULL ? code->fusion[pc] : REG_FUSE_NONE;
            const bool attr_op = op == RBC_LOAD_ATTR_OP_IC || (op == RBC_LOAD_ATTR_IC && fusion == REG_FUSE_OP);
            if((op == RBC_LOAD_SUBSCR_OP || attr_op) &&
               pc + 1 < code->code.length && !entry[pc + 1] &&
               (kind[pc + 1] == TINYJIT_SITE_ISLAND ||
                kind[pc + 1] == TINYJIT_SITE_FLOAT_ISLAND ||
                (op == RBC_LOAD_SUBSCR_OP && kind[pc + 1] == TINYJIT_SITE_HELPER &&
                 RegVM__jit_step_fn(RBC_OP(c11__getitem(RegBytecode, &code->code, pc + 1))) != NULL))) {
                const RegBytecode arithmetic = c11__getitem(RegBytecode, &code->code, pc + 1);
                const unsigned result = RBC_A(c11__getitem(RegBytecode, &code->code, pc));
                const bool uses_result = RBC_B(arithmetic) == result ||
                    (!is_arith_i8(RBC_OP(arithmetic)) && RBC_C(arithmetic) == result);
                const bool attr_return = pc + 2 < code->code.length &&
                    RBC_OP(c11__getitem(RegBytecode, &code->code, pc + 2)) == RBC_RETURN;
                if(uses_result && (attr_op ? attr_return
                                   : is_subscript_arithmetic(RBC_OP(arithmetic)))) {
                    last++;
                    floating = kind[pc + 1] == TINYJIT_SITE_FLOAT_ISLAND;
                }
            }
            if(op == RBC_LOAD_SUBSCR_OP && last == pc + 1 && pc + 2 < code->code.length &&
               !entry[pc + 1] && !entry[pc + 2] &&
               (ea->materialize == NULL || (!ea->materialize[pc + 1] && !ea->materialize[pc + 2]))) {
                const RegBytecode load = c11__getitem(RegBytecode, &code->code, pc);
                const RegBytecode prep = c11__getitem(RegBytecode, &code->code, pc + 1);
                const RegBytecode arithmetic = c11__getitem(RegBytecode, &code->code, pc + 2);
                const RegOpcode prep_op = RBC_OP(prep), arith_op = RBC_OP(arithmetic);
                bool supported_prep = prep_op == RBC_MOVE || prep_op == RBC_LOAD_I16;
                if(prep_op == RBC_LOAD_CONST && RBC_BX(prep) < (uint32_t)source->consts.length) {
                    const py_Type t = c11__at(py_TValue, &source->consts, RBC_BX(prep))->type;
                    supported_prep = t == tp_int || t == tp_float;
                }
                const bool uses_result = RBC_B(arithmetic) == RBC_A(load) ||
                    (!is_arith_i8(arith_op) && RBC_C(arithmetic) == RBC_A(load));
                const bool numeric = kind[pc + 2] == TINYJIT_SITE_ISLAND ||
                                     kind[pc + 2] == TINYJIT_SITE_FLOAT_ISLAND;
                const bool helper = kind[pc + 2] == TINYJIT_SITE_HELPER &&
                                    RegVM__jit_step_fn(arith_op) != NULL;
                if(supported_prep && RBC_A(prep) != RBC_A(load) &&
                   is_subscript_arithmetic(arith_op) && uses_result && (numeric || helper)) {
                    last = pc + 3;
                    floating = kind[pc + 2] == TINYJIT_SITE_FLOAT_ISLAND;
                }
            }
            if(op == RBC_LOAD_SUBSCR && last == pc + 1) {
                const unsigned result = RBC_A(c11__getitem(RegBytecode, &code->code, pc));
                bool intermediate_arithmetic = false;
                for(int next = pc + 1; next < code->code.length && next <= pc + 4; next++) {
                    if(entry[next] || (ea->materialize != NULL && ea->materialize[next])) break;
                    const RegBytecode word = c11__getitem(RegBytecode, &code->code, next);
                    const RegOpcode next_op = RBC_OP(word);
                    if(next_op == RBC_NOP) continue;
                    if(next_op == RBC_MOVE || next_op == RBC_LOAD_I16) {
                        if(RBC_A(word) == result) break;
                        continue;
                    }
                    if(kind[next] != TINYJIT_SITE_ISLAND || !is_subscript_arithmetic(next_op)) break;
                    const bool uses_result = RBC_B(word) == result ||
                        (!is_arith_i8(next_op) && RBC_C(word) == result);
                    if(uses_result) {
                        if(intermediate_arithmetic) last = next + 1;
                        break;
                    }
                    if(RBC_A(word) == result) break;
                    intermediate_arithmetic = true;
                }
            }
            if((op == RBC_LOAD_METHOD_CALL_IC || (op == RBC_LOAD_METHOD_IC && fusion == REG_FUSE_CALL)) &&
               pc + 1 < code->code.length && !entry[pc + 1] &&
               (RBC_OP(c11__getitem(RegBytecode, &code->code, pc + 1)) == RBC_CALL ||
                RBC_OP(c11__getitem(RegBytecode, &code->code, pc + 1)) == RBC_CALL_IC) &&
               kind[pc + 1] == TINYJIT_SITE_HELPER)
                last++;
            if((op == RBC_LOAD_GLOBAL_CALL_IC || op == RBC_LOAD_NONLOCAL_CALL_IC ||
                ((op == RBC_LOAD_GLOBAL_IC || op == RBC_LOAD_NONLOCAL_IC) && fusion == REG_FUSE_CALL)) &&
               pc + 2 < code->code.length && !entry[pc + 2] && !entry[pc + 1] &&
               RBC_OP(c11__getitem(RegBytecode, &code->code, pc + 1)) == RBC_LOAD_NIL &&
               (RBC_OP(c11__getitem(RegBytecode, &code->code, pc + 2)) == RBC_CALL ||
                RBC_OP(c11__getitem(RegBytecode, &code->code, pc + 2)) == RBC_CALL_IC) &&
               kind[pc + 2] == TINYJIT_SITE_HELPER)
                last += 2;
            if(!build_lir_island(island, code, source, entry, kind, ea, pc, last, floating)) {
                free_lir_islands(islands, count + 1);
                return false;
            }
            *max_stack = *max_stack > island->lir.local_stack_size ? *max_stack : island->lir.local_stack_size;
            *colored += island->physical_vregs;
            *spilled += island->stats.spilled_vregs;
            *lir_instructions += lir_instruction_count(&island->lir);
            count++;
            pc = last;
            floor = pc;
            continue;
        }
        if(kind[pc] != TINYJIT_SITE_ISLAND && kind[pc] != TINYJIT_SITE_FLOAT_ISLAND) {
            pc++;
            continue;
        }
        bool floating = kind[pc] == TINYJIT_SITE_FLOAT_ISLAND;
        int first = pc;
        if(kind[pc] == TINYJIT_SITE_ISLAND) {
            while(first > floor && !entry[first] &&
                  !(first >= 2 &&
                    (RBC_OP(c11__getitem(RegBytecode, &code->code, first - 2)) == RBC_CMP_BRANCH ||
                     RBC_OP(c11__getitem(RegBytecode, &code->code, first - 2)) == RBC_CMP_I8_BRANCH)) &&
                  RBC_OP(c11__getitem(RegBytecode, &code->code, first - 1)) == RBC_LOAD_I16)
                first--;
        }
        /* Prefer a region spanning branches; otherwise a straight-line island. */
        if(try_region(&islands[count], code, source, entry, kind, ea, loop_targets, first, &region_last)) {
            TinyJitIsland* island = &islands[count++];
            *max_stack = *max_stack > island->lir.local_stack_size ? *max_stack : island->lir.local_stack_size;
            *colored += island->physical_vregs;
            *spilled += island->stats.spilled_vregs;
            *lir_instructions += lir_instruction_count(&island->lir);
            if(!add_region_effect_islands(islands, count - 1, &count, code, source, entry, kind, ea,
                                          max_stack, colored, spilled, lir_instructions)) {
                free_lir_islands(islands, count + 1);
                return false;
            }
            pc = region_last;
            floor = region_last;
            continue;
        }
        bool numeric[TINYJIT_MAX_REGS] = {false};
        do {
            const RegBytecode word = c11__getitem(RegBytecode, &code->code, pc);
            const RegOpcode current = RBC_OP(word);
            if(island_effect_site(code, kind, ea, pc)) {
                memset(numeric, 0, sizeof(numeric));
            } else if(current == RBC_MOVE) {
                numeric[RBC_A(word)] = numeric[RBC_B(word)];
            } else if(current == RBC_LOAD_I16) {
                numeric[RBC_A(word)] = true;
            } else if(current == RBC_LOAD_NIL) {
                numeric[RBC_A(word)] = false;
            } else if(current != RBC_NOP) {
                numeric[RBC_B(word)] = true;
                int64_t divisor;
                if(current != RBC_NEG && current != RBC_INVERT && current != RBC_NOT &&
                   !is_arith_i8(current) && !is_compare_i8(current) &&
                   !island_const_divisor(code, entry, first, pc, current, RBC_C(word), &divisor))
                    numeric[RBC_C(word)] = true;
                numeric[RBC_A(word)] = !is_boolean_result(current);
            }
            pc++;
            if(pc >= length || pc - first >= TINYJIT_LIR_MAX_ISLAND || entry[pc]) break;
            const RegBytecode next = c11__getitem(RegBytecode, &code->code, pc);
            if(kind[pc] != (floating ? TINYJIT_SITE_FLOAT_ISLAND : TINYJIT_SITE_ISLAND) &&
               !island_effect_site(code, kind, ea, pc) &&
               RBC_OP(next) != RBC_NOP &&
               !(RBC_OP(next) == RBC_LOAD_I16 && !floating) &&
               !(RBC_OP(next) == RBC_LOAD_NIL && ea->virtual_count == 0 &&
                 (ea->materialize == NULL || !ea->materialize[pc])) &&
               !(RBC_OP(next) == RBC_MOVE &&
                 (numeric[RBC_B(next)] ||
                  (ea->virtual_count == 0 && (ea->materialize == NULL || !ea->materialize[pc]))))) break;
        } while(true);
        TinyJitIsland* island = &islands[count];
        if(!build_lir_island(island, code, source, entry, kind, ea, first, pc, floating)) {
            free_lir_islands(islands, count + 1);
            return false;
        }
        *max_stack = *max_stack > island->lir.local_stack_size
                         ? *max_stack : island->lir.local_stack_size;
        *colored += island->physical_vregs;
        *spilled += island->stats.spilled_vregs;
        *lir_instructions += (uint32_t)c11__at(JitLirBlock, &island->lir.blocks, 0)->insts.length;
        count++;
        floor = pc;
    }
    *island_count = count;
    *result = islands;
    return true;
}

/* Convert a physically allocated LIR operand to SLJIT's source addressing. */
/* The same allocated register (only registers: a fused compare never writes one). */
static bool lir_same_operand(JitLirOperand a, JitLirOperand b) {
    const sljit_s32 r = lir_phys_reg(a);
    return r >= 0 && r == lir_phys_reg(b);
}

static bool lir_source(const JitLirFunction* lir, JitLirOperand operand,
                       sljit_s32* src, sljit_sw* srcw) {
    if(operand.kind == JIT_LIR_OPERAND_IMM_I64) {
        *src = SLJIT_IMM;
        *srcw = (sljit_sw)operand.as.i64;
        return true;
    }
    sljit_s32 r = lir_phys_reg(operand);
    if(r >= 0) {
        *src = r;
        *srcw = 0;
        return true;
    }
    if(operand.kind == JIT_LIR_OPERAND_STACK_SLOT &&
       operand.as.stack_slot < (JitStackSlotId)lir->stack_slots.length) {
        const JitStackSlot* slot = c11__at(JitStackSlot, &lir->stack_slots, operand.as.stack_slot);
        *src = SLJIT_MEM1(SLJIT_SP);
        *srcw = (sljit_sw)slot->offset;
        return true;
    }
    return false;
}

/*
 * Python floor division / modulo restricted to the RegVM int fast-path domain:
 * a zero divisor (ZeroDivisionError) and INT64_MIN operands (where the
 * interpreter's i64_abs-based helpers overflow) deoptimize to the interpreter,
 * so native and interpreted results are always identical.
 */
/* `rhs` and `lhs` must not live in R0/R1 (both are re-read after DIVMOD
 * clobbers them); `dst` may be any register or memory operand. */
static void emit_divmod(TinyJitEmitter* out, JitLirOpcode op, sljit_s32 dst, sljit_sw dstw,
                        sljit_s32 lhs, sljit_sw lhsw, sljit_s32 rhs, sljit_sw rhsw, int pc, uint32_t facts) {
    struct sljit_compiler* c = out->compiler;
    /* The checks the operands' known facts (JIT_IMM_DIV_*) leave: a zero
     * divisor; an INT64_MIN divisor or dividend (the interpreter's cases). */
    const bool check_zero = (facts & (JIT_IMM_DIV_RHS_NONZERO | JIT_IMM_DIV_RHS_POSITIVE)) == 0;
    const bool check_rhs_min = (facts & (JIT_IMM_DIV_RHS_NOT_MIN | JIT_IMM_DIV_RHS_POSITIVE)) == 0;
    const bool check_lhs_min = (facts & (JIT_IMM_DIV_LHS_NOT_MIN | JIT_IMM_DIV_LHS_NONNEG)) == 0;
    const bool floored = (facts & JIT_IMM_DIV_LHS_NONNEG) && (facts & JIT_IMM_DIV_RHS_POSITIVE);
    if(sljit_has_cpu_feature(SLJIT_HAS_DIVR) == 1 && lir_is_gpr(dst) && lir_is_gpr(lhs) && lir_is_gpr(rhs)) {
        /* Division straight from and into colored registers (AArch64 sdiv). */
        if(check_zero) emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_EQUAL, rhs, 0, SLJIT_IMM, 0), pc);
        if(check_rhs_min) emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_EQUAL, rhs, 0, SLJIT_IMM, INT64_MIN), pc);
        if(check_lhs_min) emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_EQUAL, lhs, 0, SLJIT_IMM, INT64_MIN), pc);
        const bool div = op == JIT_LIR_DIV_I64;
        /* The quotient in dst when the operands are still needed after it
         * (the remainder, the floor fix) and dst is one of them: R0 then. */
        const bool qdirect = div && floored;
        const sljit_s32 q = (qdirect || (dst != lhs && dst != rhs)) ? dst : SLJIT_R0;
        sljit_emit_op2r(c, SLJIT_DIVR_SW, q, lhs, 0, rhs, 0);
        if(qdirect) {
            if(q != dst) sljit_emit_op1(c, SLJIT_MOV, dst, 0, q, 0);
            return;
        }
        /* The remainder: lhs - q * rhs, in dst for a modulo unless dst is still needed. */
        const sljit_s32 r = (!div && dst != q && dst != rhs && dst != lhs) ? dst : SLJIT_R1;
        sljit_emit_op2(c, SLJIT_MUL, r, 0, q, 0, rhs, 0);
        sljit_emit_op2(c, SLJIT_SUB, r, 0, lhs, 0, r, 0);
        if(!floored) {
            /* Truncated -> floored when the remainder's sign differs from the divisor's. */
            struct sljit_jump* exact = sljit_emit_cmp(c, SLJIT_EQUAL, r, 0, SLJIT_IMM, 0);
            struct sljit_jump* rem_negative = sljit_emit_cmp(c, SLJIT_SIG_LESS, r, 0, SLJIT_IMM, 0);
            struct sljit_jump* same_sign_pos = sljit_emit_cmp(c, SLJIT_SIG_GREATER_EQUAL, rhs, 0, SLJIT_IMM, 0);
            struct sljit_jump* to_adjust = sljit_emit_jump(c, SLJIT_JUMP);
            struct sljit_label* negative = sljit_emit_label(c);
            struct sljit_jump* same_sign_neg = sljit_emit_cmp(c, SLJIT_SIG_LESS, rhs, 0, SLJIT_IMM, 0);
            struct sljit_label* adjust = sljit_emit_label(c);
            if(div) sljit_emit_op2(c, SLJIT_SUB, q, 0, q, 0, SLJIT_IMM, 1);
            else sljit_emit_op2(c, SLJIT_ADD, r, 0, r, 0, rhs, 0);
            struct sljit_label* done = sljit_emit_label(c);
            if(exact == NULL || rem_negative == NULL || same_sign_pos == NULL || to_adjust == NULL ||
               negative == NULL || same_sign_neg == NULL || adjust == NULL || done == NULL) {
                out->failed = true;
                return;
            }
            sljit_set_label(rem_negative, negative);
            sljit_set_label(to_adjust, adjust);
            sljit_set_label(exact, done);
            sljit_set_label(same_sign_pos, done);
            sljit_set_label(same_sign_neg, done);
        }
        const sljit_s32 result = div ? q : r;
        if(result != dst) sljit_emit_op1(c, SLJIT_MOV, dst, 0, result, 0);
        return;
    }
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, rhs, rhsw);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, lhs, lhsw);
    if(check_zero && check_rhs_min && check_lhs_min && sljit_has_cpu_feature(SLJIT_HAS_CCMP) == 1) {
        /* One exit for a zero or INT64_MIN divisor and an INT64_MIN dividend. */
        sljit_emit_op2u(c, SLJIT_SUB | SLJIT_SET_Z, SLJIT_R1, 0, SLJIT_IMM, 0);
        sljit_emit_ccmp(c, SLJIT_SUB | SLJIT_SET_Z, SLJIT_NOT_EQUAL, SLJIT_EQUAL, SLJIT_R1, 0, SLJIT_IMM, INT64_MIN);
        sljit_emit_ccmp(c, SLJIT_SUB | SLJIT_SET_Z, SLJIT_NOT_EQUAL, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, INT64_MIN);
        emit_guard_exit(out, sljit_emit_jump(c, SLJIT_EQUAL), pc);
    } else {
        if(check_zero) emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R1, 0, SLJIT_IMM, 0), pc);
        if(check_rhs_min) emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R1, 0, SLJIT_IMM, INT64_MIN), pc);
        if(check_lhs_min) emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, INT64_MIN), pc);
    }
#if defined(SLJIT_CONFIG_X86_64) && SLJIT_CONFIG_X86_64
    /* x86-64 division is substantially cheaper at 32 bits. Nonnegative
     * operands in this range also need no Python floor-sign correction.
     * Unsigned comparisons reject negative values as well as large ones. */
    struct sljit_jump* wide_lhs = sljit_emit_cmp(c, SLJIT_GREATER, SLJIT_R0, 0, SLJIT_IMM, UINT32_MAX);
    struct sljit_jump* wide_rhs = sljit_emit_cmp(c, SLJIT_GREATER, SLJIT_R1, 0, SLJIT_IMM, UINT32_MAX);
    sljit_emit_op0(c, SLJIT_DIVMOD_U32);
    const sljit_s32 narrow_result = op == JIT_LIR_DIV_I64 ? SLJIT_R0 : SLJIT_R1;
    /* MOV_U32 to memory writes only four bytes. Extend in a register first,
     * then write the full value even when the allocator chose a spill slot. */
    sljit_emit_op1(c, SLJIT_MOV_U32, narrow_result, 0, narrow_result, 0);
    sljit_emit_op1(c, SLJIT_MOV, dst, dstw, narrow_result, 0);
    struct sljit_jump* narrow_done = sljit_emit_jump(c, SLJIT_JUMP);
    struct sljit_label* wide = sljit_emit_label(c);
    if(wide_lhs == NULL || wide_rhs == NULL || narrow_done == NULL || wide == NULL) {
        out->failed = true;
        return;
    }
    sljit_set_label(wide_lhs, wide);
    sljit_set_label(wide_rhs, wide);
#endif
    /* Only R0, R1 and SLJIT's private temporary are touched; colored values survive. */
    sljit_emit_op0(c, SLJIT_DIVMOD_SW); /* R0 = truncated quotient, R1 = remainder */
    if(floored) {
        sljit_emit_op1(c, SLJIT_MOV, dst, dstw, op == JIT_LIR_DIV_I64 ? SLJIT_R0 : SLJIT_R1, 0);
#if defined(SLJIT_CONFIG_X86_64) && SLJIT_CONFIG_X86_64
        struct sljit_label* finished_early = sljit_emit_label(c);
        if(finished_early == NULL) out->failed = true;
        else sljit_set_label(narrow_done, finished_early);
#endif
        return;
    }

    /* Truncated -> floored: adjust when the remainder's sign differs from the divisor's. */
    struct sljit_jump* exact = sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R1, 0, SLJIT_IMM, 0);
    struct sljit_jump* rem_negative = sljit_emit_cmp(c, SLJIT_SIG_LESS, SLJIT_R1, 0, SLJIT_IMM, 0);
    /* rhs is a colored register (never R0/R1) or a spill slot, so it is still intact. */
    struct sljit_jump* same_sign_pos = sljit_emit_cmp(c, SLJIT_SIG_GREATER_EQUAL,
                                                       rhs, rhsw, SLJIT_IMM, 0);
    struct sljit_jump* to_adjust = sljit_emit_jump(c, SLJIT_JUMP);
    struct sljit_label* negative = sljit_emit_label(c);
    struct sljit_jump* same_sign_neg = sljit_emit_cmp(c, SLJIT_SIG_LESS, rhs, rhsw, SLJIT_IMM, 0);
    struct sljit_label* adjust = sljit_emit_label(c);
    sljit_emit_op2(c, SLJIT_SUB, SLJIT_R0, 0, SLJIT_R0, 0, SLJIT_IMM, 1);
    sljit_emit_op2(c, SLJIT_ADD, SLJIT_R1, 0, SLJIT_R1, 0, rhs, rhsw);
    struct sljit_label* done = sljit_emit_label(c);
    if(exact == NULL || rem_negative == NULL || same_sign_pos == NULL || to_adjust == NULL ||
       negative == NULL || same_sign_neg == NULL || adjust == NULL || done == NULL) {
        out->failed = true;
        return;
    }
    sljit_set_label(rem_negative, negative);
    sljit_set_label(to_adjust, adjust);
    sljit_set_label(exact, done);
    sljit_set_label(same_sign_pos, done);
    sljit_set_label(same_sign_neg, done);
    sljit_emit_op1(c, SLJIT_MOV, dst, dstw, op == JIT_LIR_DIV_I64 ? SLJIT_R0 : SLJIT_R1, 0);
#if defined(SLJIT_CONFIG_X86_64) && SLJIT_CONFIG_X86_64
    struct sljit_label* finished = sljit_emit_label(c);
    if(finished == NULL) out->failed = true;
    else sljit_set_label(narrow_done, finished);
#endif
}

/* Hacker's Delight signed magic number for 64-bit division by d >= 3, d not a power of 2. */
static void divisor_magic(int64_t d, int64_t* magic, int* shift) {
    const uint64_t two63 = UINT64_C(1) << 63;
    const uint64_t ad = (uint64_t)d;
    const uint64_t anc = two63 - 1 - two63 % ad;
    int p = 63;
    uint64_t q1 = two63 / anc, r1 = two63 - q1 * anc;
    uint64_t q2 = two63 / ad, r2 = two63 - q2 * ad;
    uint64_t delta;
    do {
        p++;
        q1 *= 2;
        r1 *= 2;
        if(r1 >= anc) { q1++; r1 -= anc; }
        q2 *= 2;
        r2 *= 2;
        if(r2 >= ad) { q2++; r2 -= ad; }
        delta = ad - r2;
    } while(q1 < delta || (q1 == delta && r1 == 0));
    *magic = (int64_t)(q2 + 1);
    *shift = p - 64;
}

/*
 * Python floor division / modulo by a constant d >= 1 without a hardware
 * division. Every n works, INT64_MIN included: only a division by -1
 * overflows. Powers of two are a shift / mask (two's complement already rounds
 * toward -inf); other divisors use a multiply-high by a magic number for the
 * truncated quotient, then the floor correction. Only R0/R1 are used as
 * temporaries.
 */
static void emit_divmod_const(TinyJitEmitter* out, JitLirOpcode op, sljit_s32 dst, sljit_sw dstw,
                              sljit_s32 lhs, sljit_sw lhsw, int64_t d, int pc, sljit_s32 magic_src,
                              sljit_sw magic_srcw, bool nonneg) {
    struct sljit_compiler* c = out->compiler;
    const bool div = op == JIT_LIR_DIV_I64;
    (void)pc;
    if(d == 1) {
        sljit_emit_op1(c, SLJIT_MOV, dst, dstw, div ? lhs : SLJIT_IMM, div ? lhsw : 0);
        return;
    }
    if((d & (d - 1)) == 0) {
        int k = 0;
        while((INT64_C(1) << k) != d) k++;
        if(div) sljit_emit_op2(c, SLJIT_ASHR, dst, dstw, lhs, lhsw, SLJIT_IMM, k);
        else sljit_emit_op2(c, SLJIT_AND, dst, dstw, lhs, lhsw, SLJIT_IMM, (sljit_sw)(d - 1));
        return;
    }
#if defined(SLJIT_CONFIG_X86_64) && SLJIT_CONFIG_X86_64
    struct sljit_jump* narrow_done = NULL;
    if(d <= INT32_MAX) {
        unsigned log = 0;
        for(uint64_t v = (uint64_t)d; v > 1; v >>= 1) log++;
        const uint64_t scale = UINT64_C(1) << (32 + log);
        const uint64_t multiplier = (scale + (uint64_t)d - 1) / (uint64_t)d;
        /* When the rounding error is below 2^log, the rounded-up reciprocal
         * gives floor(n/d) for every uint32 n. Otherwise retain the general
         * signed magic path below. The 32x32 product fits in one 64-bit GPR. */
        if(multiplier * (uint64_t)d - scale < (UINT64_C(1) << log)) {
            sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, lhs, lhsw);
            struct sljit_jump* wide = sljit_emit_cmp(c, SLJIT_GREATER, SLJIT_R0, 0,
                                                    SLJIT_IMM, UINT32_MAX);
            sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_IMM, (sljit_sw)multiplier);
            sljit_emit_op2(c, SLJIT_MUL, SLJIT_R1, 0, SLJIT_R0, 0, SLJIT_R1, 0);
            sljit_emit_op2(c, SLJIT_LSHR, SLJIT_R1, 0, SLJIT_R1, 0, SLJIT_IMM, 32 + log);
            if(!div) {
                sljit_emit_op2(c, SLJIT_MUL, SLJIT_R1, 0, SLJIT_R1, 0, SLJIT_IMM, (sljit_sw)d);
                sljit_emit_op2(c, SLJIT_SUB, SLJIT_R0, 0, SLJIT_R0, 0, SLJIT_R1, 0);
            }
            sljit_emit_op1(c, SLJIT_MOV, dst, dstw, div ? SLJIT_R1 : SLJIT_R0, 0);
            narrow_done = sljit_emit_jump(c, SLJIT_JUMP);
            struct sljit_label* wide_label = sljit_emit_label(c);
            if(wide == NULL || narrow_done == NULL || wide_label == NULL) {
                out->failed = true;
                return;
            }
            sljit_set_label(wide, wide_label);
        }
    }
#endif
    int64_t magic;
    int shift;
    divisor_magic(d, &magic, &shift);
    /* The multiplier: a register the region keeps it in (region_divmod_magic),
     * else loaded into R1. */
    sljit_s32 mreg = SLJIT_R1;
    if(magic_src != SLJIT_IMM && lir_is_gpr(magic_src)) mreg = magic_src;
    else if(magic_src != SLJIT_IMM) sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, magic_src, magic_srcw);
    else sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_IMM, (sljit_sw)magic);
    /* The quotient is built in dst when that is a register other than lhs
     * (lhs is read again below), the remainder in dst when it is a register:
     * no final move. R0 / R1 otherwise. */
    const sljit_s32 qreg = div && lir_is_gpr(dst) && dst != lhs ? dst : SLJIT_R0;
    const sljit_s32 rreg = !div && lir_is_gpr(dst) ? dst : SLJIT_R1;
    /* qreg = the high word of n * magic: one SMULH (x86-64: IMUL, rax and rdx
     * being R0 and SLJIT's temporary), or the double-word product's high half. */
    if(sljit_has_cpu_feature(SLJIT_HAS_MULH)) {
        sljit_emit_op2r(c, SLJIT_MULH_SW, qreg, lhs, lhsw, mreg, 0);
    } else {
        if(mreg != SLJIT_R1) sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, mreg, 0);
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, lhs, lhsw);
        sljit_emit_op0(c, SLJIT_LMUL_SW); /* R1:R0 = n * magic */
        sljit_emit_op1(c, SLJIT_MOV, qreg, 0, SLJIT_R1, 0);
    }
    if(magic < 0) sljit_emit_op2(c, SLJIT_ADD, qreg, 0, qreg, 0, lhs, lhsw);
    if(shift > 0) sljit_emit_op2(c, SLJIT_ASHR, qreg, 0, qreg, 0, SLJIT_IMM, shift);
    if(!nonneg) {
        /* The sign bit rounds a negative truncated quotient back up. */
        sljit_emit_op2(c, SLJIT_LSHR, SLJIT_R1, 0, lhs, lhsw, SLJIT_IMM, 63);
        sljit_emit_op2(c, SLJIT_ADD, qreg, 0, qreg, 0, SLJIT_R1, 0); /* truncated q */
    }
    if(!div || !nonneg) {
        sljit_emit_op2(c, SLJIT_MUL, SLJIT_R1, 0, qreg, 0, SLJIT_IMM, (sljit_sw)d);
        sljit_emit_op2(c, SLJIT_SUB, rreg, 0, lhs, lhsw, SLJIT_R1, 0); /* truncated r */
    }
    if(!nonneg) {
        /* Floor: a negative remainder (d > 0) moves the quotient down by one
         * and the remainder up by d. A branch: Python code rarely divides
         * negative numbers, and a predicted branch adds no latency where a
         * branch-free fix (r >> 63, masked) adds three dependent operations.
         * A dividend known to be >= 0 (JIT_IMM_DIV_LHS_NONNEG) needs none of it. */
        struct sljit_jump* floor_ok = sljit_emit_cmp(c, SLJIT_SIG_GREATER_EQUAL, rreg, 0, SLJIT_IMM, 0);
        if(!div) sljit_emit_op2(c, SLJIT_ADD, rreg, 0, rreg, 0, SLJIT_IMM, (sljit_sw)d);
        else sljit_emit_op2(c, SLJIT_SUB, qreg, 0, qreg, 0, SLJIT_IMM, 1);
        struct sljit_label* done = sljit_emit_label(c);
        if(floor_ok == NULL || done == NULL) {
            out->failed = true;
            return;
        }
        sljit_set_label(floor_ok, done);
    }
    if(div ? qreg != dst : rreg != dst) sljit_emit_op1(c, SLJIT_MOV, dst, dstw, div ? qreg : rreg, 0);
#if defined(SLJIT_CONFIG_X86_64) && SLJIT_CONFIG_X86_64
    if(narrow_done != NULL) {
        struct sljit_label* finished = sljit_emit_label(c);
        if(finished == NULL) out->failed = true;
        else sljit_set_label(narrow_done, finished);
    }
#endif
}

static bool emit_lir_int_binary(TinyJitEmitter* out, const JitLirFunction* lir,
                                const JitLirInst* inst, int pc) {
    struct sljit_compiler* c = out->compiler;
    const JitLirOperand* defs = jit_lir_inst_defs(lir, inst);
    const JitLirOperand* uses = jit_lir_inst_uses(lir, inst);
    const bool divmod = inst->op == JIT_LIR_DIV_I64 || inst->op == JIT_LIR_MOD_I64;
    if(inst->defs.count != 1 || (inst->uses.count != 2 && !(divmod && inst->uses.count == 3))) return false;
    const sljit_s32 dst = lir_phys_reg(defs[0]);
    sljit_s32 lhs, rhs, magic = 0;
    sljit_sw lhsw, rhsw, magicw = 0;
    if(dst < 0 || !lir_source(lir, uses[0], &lhs, &lhsw) ||
       !lir_source(lir, uses[1], &rhs, &rhsw)) return false;
    /* The magic multiplier in a register (region_divmod_magic). */
    const bool have_magic = inst->uses.count == 3 && lir_source(lir, uses[2], &magic, &magicw);
    switch(inst->op) {
        case JIT_LIR_ADD_I64:
        case JIT_LIR_SUB_I64:
        case JIT_LIR_MUL_I64: {
            const sljit_s32 op = inst->op == JIT_LIR_ADD_I64 ? SLJIT_ADD :
                                 inst->op == JIT_LIR_SUB_I64 ? SLJIT_SUB : SLJIT_MUL;
            if(inst->imm.u32 == TINYJIT_INT_WRAPS) { /* cannot overflow (ranges) or wraps by design */
                sljit_emit_op2(c, op, dst, 0, lhs, lhsw, rhs, rhsw);
                return true;
            }
            /* The interpreter wraps on overflow; resume it to get its exact result. */
            sljit_emit_op2(c, op | SLJIT_SET_OVERFLOW, dst, 0, lhs, lhsw, rhs, rhsw);
            emit_guard_exit(out, sljit_emit_jump(c, SLJIT_OVERFLOW), pc);
            /* The result took the first operand's register (RESTORABLE): the
             * exit gets the operand back (wrapping arithmetic is exact). */
            if(inst->op != JIT_LIR_MUL_I64 && lhs == dst && lhsw == 0 && (inst->flags & JIT_LIR_FLAG_RESTORABLE) != 0u &&
               out->guard_sink != NULL)
                out->exit_restore = (TinyExitRestore){inst->op == JIT_LIR_ADD_I64 ? SLJIT_SUB : SLJIT_ADD, dst, rhs, rhsw};
            return true;
        }
        case JIT_LIR_AND_I64:
        case JIT_LIR_OR_I64:
        case JIT_LIR_XOR_I64: {
            const sljit_s32 op = inst->op == JIT_LIR_AND_I64 ? SLJIT_AND :
                                 inst->op == JIT_LIR_OR_I64 ? SLJIT_OR : SLJIT_XOR;
            sljit_emit_op2(c, op, dst, 0, lhs, lhsw, rhs, rhsw);
            return true;
        }
        case JIT_LIR_SHL_I64:
        case JIT_LIR_SHR_I64:
            /* Negative or >= 64 shift counts are not defined by the int fast path. */
            if(rhs == SLJIT_IMM) {
                if((sljit_uw)rhsw >= 64u) emit_guard_exit(out, sljit_emit_jump(c, SLJIT_JUMP), pc);
            } else {
                emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_GREATER_EQUAL, rhs, rhsw,
                                                    SLJIT_IMM, 64), pc);
            }
            if(inst->op == JIT_LIR_SHL_I64) emit_shl_fits_guard(out, lhs, lhsw, rhs, rhsw, SLJIT_R0, pc);
            sljit_emit_op2(c, inst->op == JIT_LIR_SHL_I64 ? SLJIT_SHL : SLJIT_ASHR,
                           dst, 0, lhs, lhsw, rhs, rhsw);
            return true;
        case JIT_LIR_DIV_I64:
        case JIT_LIR_MOD_I64:
            if(rhs == SLJIT_IMM) {
                /* Only island_const_divisor() produces this operand: d >= 1. */
                if(rhsw >= 1)
                    emit_divmod_const(out, inst->op, dst, 0, lhs, lhsw, (int64_t)rhsw, pc,
                                      have_magic ? magic : SLJIT_IMM, magicw,
                                      (inst->imm.u32 & JIT_IMM_DIV_LHS_NONNEG) != 0);
                else emit_divmod(out, inst->op, dst, 0, lhs, lhsw, rhs, rhsw, pc, inst->imm.u32);
                return true;
            }
            emit_divmod(out, inst->op, dst, 0, lhs, lhsw, rhs, rhsw, pc, inst->imm.u32);
            return true;
        default: return false;
    }
}

/* A scalar store kills a virtual alias only after its guards have succeeded. */
static void emit_scalar_alias_clear(TinyJitEmitter* out, unsigned dst) {
    for(int i = 0; i < out->ea->virtual_count; i++) {
        const int bit = out->ea->virtuals[i].reg_bit[dst];
        if(bit < 0) continue;
        sljit_emit_op2(out->compiler, SLJIT_AND, SLJIT_MEM1(SLJIT_S1), RUN_MASK(i),
                       SLJIT_MEM1(SLJIT_S1), RUN_MASK(i),
                       SLJIT_IMM, (sljit_sw)~(UINT64_C(1) << bit));
    }
}

/* A guard of this island instruction needs its deferred writes performed. */
static bool add_exit_stub(TinyJitEmitter* out, const TinyJitIsland* island, JitLirStateId state, int pc) {
    if(out->island_exits.count == 0) return true;
    if(out->stub_count == out->stub_capacity) {
        if(out->stub_capacity > UINT32_MAX / 2u) return false;
        uint32_t capacity = out->stub_capacity == 0 ? 16u : out->stub_capacity * 2u;
        TinyExitStub* stubs = grow_scratch(out->arena, out->stubs, out->stub_count,
                                           capacity, sizeof(*stubs));
        if(stubs == NULL) return false;
        out->stubs = stubs;
        out->stub_capacity = capacity;
    }
    TinyExitStub* stub = &out->stubs[out->stub_count];
    memset(stub, 0, sizeof(*stub));
    stub->jumps.arena = out->arena;
    stub->island = island;
    stub->state = state;
    stub->pc = pc;
    stub->restore = out->exit_restore;
    out->exit_restore.op = 0;
    for(uint32_t i = 0; i < out->island_exits.count; i++) {
        if(!jump_list_push(&stub->jumps, out->island_exits.items[i])) {
            jump_list_free(&stub->jumps);
            return false;
        }
    }
    out->island_exits.count = 0;
    out->stub_count++;
    return true;
}

/*
 * Write a value from its allocated location into the py_TValue at [base + at]:
 * kind 0 int, 1 bool, 2 float (header and payload); a value carried as raw
 * words writes one word: 4 the first word, 5 a GPR payload, 6 an FPR payload.
 */
/* Whether the target stores a register pair in one instruction. (Not asked
 * with SLJIT_MEM_SUPP: the AArch64 register-pair path of sljit_emit_mem
 * ignores that flag and emits the store.) */
static bool emit_pair_store_supported(void) {
#if defined(SLJIT_CONFIG_ARM_64) && SLJIT_CONFIG_ARM_64
    return true;
#else
    return false;
#endif
}

static bool emit_value_write(TinyJitEmitter* out, const JitLirFunction* lir, JitLirOperand value,
                             sljit_s32 base, sljit_sw at, unsigned kind) {
    _Static_assert(offsetof(py_TValue, type) == 0 && offsetof(py_TValue, _i64) == 8, "py_TValue header layout");
    struct sljit_compiler* c = out->compiler;
    sljit_s32 src;
    sljit_sw srcw;
    if(!lir_source(lir, value, &src, &srcw)) return false;
    const sljit_sw payload = at + (sljit_sw)offsetof(py_TValue, _i64);
    switch(kind) {
        case 0u:
        case 1u:
#if !(defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__)
            /* Header and payload in one store pair (AArch64 stp) when the value
             * is in a register: the header word goes through whichever of
             * R0/R1 the value is not (colored values never live there). */
            if(lir_is_gpr(src) && base != SLJIT_R1 && (base != SLJIT_R0 || src != SLJIT_R1) &&
               emit_pair_store_supported()) {
                const sljit_s32 header = src == SLJIT_R1 ? SLJIT_R0 : SLJIT_R1;
                sljit_emit_op1(c, SLJIT_MOV, header, 0, SLJIT_IMM, scalar_header_word(kind == 0u ? tp_int : tp_bool));
                sljit_emit_mem(c, SLJIT_MOV | SLJIT_MEM_STORE, SLJIT_REG_PAIR(header, src), SLJIT_MEM1(base), at);
                return true;
            }
#endif
            sljit_emit_op1(c, SLJIT_MOV, SLJIT_MEM1(base), at, SLJIT_IMM,
                           scalar_header_word(kind == 0u ? tp_int : tp_bool));
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
            if(kind == 1u) {
                sljit_emit_op1(c, SLJIT_MOV_U8, SLJIT_MEM1(base), at + (sljit_sw)offsetof(py_TValue, _bool), src, srcw);
                return true;
            }
#endif
            /* A bool's 0 or 1 fills the whole payload word (no partial store). */
            sljit_emit_op1(c, SLJIT_MOV, SLJIT_MEM1(base), payload, src, srcw);
            return true;
        case 2u:
        case 6u:
            if(src == SLJIT_IMM) return false; /* F64 constants keep FPR definitions */
            if(kind == 2u)
                sljit_emit_op1(c, SLJIT_MOV, SLJIT_MEM1(base), at, SLJIT_IMM, scalar_header_word(tp_float));
            if(src & SLJIT_MEM) {
                sljit_emit_fop1(c, SLJIT_MOV_F64, SLJIT_FR0, 0, src, srcw);
                src = SLJIT_FR0;
                srcw = 0;
            }
            sljit_emit_fop1(c, SLJIT_MOV_F64, SLJIT_MEM1(base), at + (sljit_sw)offsetof(py_TValue, _f64), src, srcw);
            return true;
        case 4u:
        case 5u:
            sljit_emit_op1(c, SLJIT_MOV, SLJIT_MEM1(base), kind == 4u ? at : payload, src, srcw);
            return true;
        default: return false;
    }
}

/* Write one deferred register from its allocated location. */
static bool emit_deferred_write(TinyJitEmitter* out, const JitLirFunction* lir, JitLirOperand value,
                                unsigned reg, unsigned kind) {
    if(reg >= TINYJIT_MAX_REGS) return false;
    return emit_value_write(out, lir, value, SLJIT_S0, field_offset(reg, 0), kind);
}

/* R0 = run->global_slots[k] (the NameDict_KV of a region's global). */
static void emit_global_slot_address(struct sljit_compiler* c, unsigned k) {
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S1),
                   RUN_FIELD(global_slots) + (sljit_sw)(k * sizeof(NameDict_KV*)));
}

static void free_exit_stubs(TinyJitEmitter* out) {
    for(uint32_t i = 0; i < out->stub_count; i++) jump_list_free(&out->stubs[i].jumps);
    out->stubs = NULL;
    out->stub_count = out->stub_capacity = 0;
    jump_list_free(&out->island_exits);
    out->block_jumps = NULL;
    out->block_jump_count = out->block_jump_capacity = 0;
}

static bool block_jump(TinyJitEmitter* out, struct sljit_jump* jump, uint32_t block) {
    if(jump == NULL) return false;
    if(out->block_jump_count == out->block_jump_capacity) {
        if(out->block_jump_capacity > UINT32_MAX / 2u) return false;
        uint32_t capacity = out->block_jump_capacity == 0 ? 32u : out->block_jump_capacity * 2u;
        TinyBlockJump* jumps = grow_scratch(out->arena, out->block_jumps, out->block_jump_count,
                                             capacity, sizeof(*jumps));
        if(jumps == NULL) return false;
        out->block_jumps = jumps;
        out->block_jump_capacity = capacity;
    }
    out->block_jumps[out->block_jump_count++] = (TinyBlockJump){jump, block};
    return true;
}

/* Parallel-copy moves between allocated locations (phi resolution). */
static bool emit_lir_copy(TinyJitEmitter* out, const JitLirFunction* lir, const JitLirInst* inst) {
    struct sljit_compiler* c = out->compiler;
    if(inst->defs.count != 1 || inst->uses.count != 1) return false;
    const JitLirOperand def = jit_lir_inst_defs(lir, inst)[0];
    const JitLirOperand use = jit_lir_inst_uses(lir, inst)[0];
    sljit_s32 d, s;
    sljit_sw dw, sw;
    if(!lir_source(lir, def, &d, &dw) || !lir_source(lir, use, &s, &sw) || d == SLJIT_IMM) return false;
    const bool floating = (def.kind == JIT_LIR_OPERAND_PREG && preg_is_fpr(def.as.preg)) ||
                          (use.kind == JIT_LIR_OPERAND_PREG && preg_is_fpr(use.as.preg)) ||
                          def.type.representation == JIT_TYPE_F64;
    if(!floating) {
        sljit_emit_op1(c, SLJIT_MOV, d, dw, s, sw);
    } else if(s == SLJIT_IMM) {
        return false; /* F64 constants keep FPR definitions */
    } else if((d & SLJIT_MEM) && (s & SLJIT_MEM)) {
        sljit_emit_fop1(c, SLJIT_MOV_F64, SLJIT_FR0, 0, s, sw);
        sljit_emit_fop1(c, SLJIT_MOV_F64, d, dw, SLJIT_FR0, 0);
    } else {
        sljit_emit_fop1(c, SLJIT_MOV_F64, d, dw, s, sw);
    }
    return true;
}

/* The range iterator at [obj] goes on from `cur` (clobbered): current = cur +
 * step, or the stop when that overflows, like RangeIterator__advance(). */
static void emit_range_advance(struct sljit_compiler* c, sljit_s32 obj, sljit_s32 cur, sljit_sw current,
                               sljit_sw stop, sljit_sw step) {
    sljit_emit_op2(c, SLJIT_ADD | SLJIT_SET_OVERFLOW, cur, 0, cur, 0, SLJIT_MEM1(obj), step);
    struct sljit_jump* fine = sljit_emit_jump(c, SLJIT_NOT_OVERFLOW);
    sljit_emit_op1(c, SLJIT_MOV, cur, 0, SLJIT_MEM1(obj), stop);
    struct sljit_label* store = sljit_emit_label(c);
    if(fine != NULL && store != NULL) sljit_set_label(fine, store);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_MEM1(obj), current, cur, 0);
}

/* FOR_ITER/FOR_RANGE heading a loop region: advance a range iterator in place,
 * write R[a + 1] and set the result to 1, or 0 once exhausted. Only R0/R1 are
 * touched, so region values stay in their registers. */
/* FOR_LIST/FOR_TUPLE heading a loop region: the exact iterators advance in
 * place (list data and length are reloaded every step, as the body may
 * resize the list); other iterator types resume the interpreter. */
/* R1 = List*, R0 = an in-bounds index. Decode into a frame value using only
 * the emitter's two scratch registers; no call or allocation is involved. */
static bool emit_list_value(TinyJitEmitter* out, unsigned target) {
    struct sljit_compiler* c = out->compiler;
    const sljit_sw payload = field_offset(target, offsetof(py_TValue, _i64));
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_MEM1(SLJIT_S0), payload, SLJIT_R0, 0);
    sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_R1), offsetof(List, item_type));
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R1), offsetof(List, data));
    const py_Type types[] = {tp_bool, tp_int, tp_float};
    struct sljit_jump* cases[3];
    struct sljit_jump* done[3];
    for(int i = 0; i < 3; i++)
        cases[i] = sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, types[i]);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0), payload);
    emit_value_index(c, SLJIT_R1, SLJIT_R1, 0, SLJIT_R0, 0);
    for(size_t i = 0; i < sizeof(py_TValue); i += sizeof(uint64_t)) {
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_R1), (sljit_sw)i);
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_MEM1(SLJIT_S0), field_offset(target, i), SLJIT_R0, 0);
    }
    done[0] = sljit_emit_jump(c, SLJIT_JUMP);
    for(int i = 0; i < 3; i++) {
        struct sljit_label* label = sljit_emit_label(c);
        if(cases[i] == NULL || label == NULL) return false;
        sljit_set_label(cases[i], label);
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0), payload);
        if(types[i] == tp_bool)
            sljit_emit_op2(c, SLJIT_ADD, SLJIT_R1, 0, SLJIT_R1, 0, SLJIT_R0, 0);
        else
            sljit_emit_op2_shift(c,
                                 SLJIT_ADD | SLJIT_SHL_IMM,
                                 SLJIT_R1,
                                 0,
                                 SLJIT_R1,
                                 0,
                                 SLJIT_R0,
                                 0,
                                 3);
        sljit_emit_op1(c,
                       types[i] == tp_bool ? SLJIT_MOV_U8 : SLJIT_MOV,
                       SLJIT_R0,
                       0,
                       SLJIT_MEM1(SLJIT_R1),
                       0);
        sljit_emit_op1(c,
                       SLJIT_MOV,
                       SLJIT_MEM1(SLJIT_S0),
                       field_offset(target, 0),
                       SLJIT_IMM,
                       scalar_header_word(types[i]));
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
        if(types[i] == tp_bool)
            sljit_emit_op2(c, SLJIT_SHL, SLJIT_R0, 0, SLJIT_R0, 0, SLJIT_IMM, 56);
#endif
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_MEM1(SLJIT_S0), payload, SLJIT_R0, 0);
        if(i != 2) done[i + 1] = sljit_emit_jump(c, SLJIT_JUMP);
    }
    struct sljit_label* end = sljit_emit_label(c);
    if(end == NULL) return false;
    for(int i = 0; i < 3; i++) {
        if(done[i] == NULL) return false;
        sljit_set_label(done[i], end);
    }
    return sljit_get_compiler_error(c) == SLJIT_SUCCESS;
}

static bool emit_region_seq_next(TinyJitEmitter* out, unsigned a, bool list, sljit_s32 dst, sljit_sw dstw,
                                 int pc) {
    struct sljit_compiler* c = out->compiler;
    const sljit_sw ud = (sljit_sw)(offsetof(PyObject, flex) + sizeof(py_TValue));
    const sljit_sw index = ud + (sljit_sw)(list ? offsetof(list_iterator, index) : offsetof(tuple_iterator, index));
    sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0), field_offset(a, offsetof(py_TValue, type)));
    emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM,
                                        list ? tp_list_iterator : tp_tuple_iterator), pc);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0), field_offset(a, offsetof(py_TValue, _obj)));
    emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL | SLJIT_32, SLJIT_MEM1(SLJIT_R0),
                                        (sljit_sw)offsetof(PyObject, slots), SLJIT_IMM, 1), pc);
    struct sljit_jump* exhausted;
    if(list) {
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0), ud + (sljit_sw)offsetof(list_iterator, vec));
        exhausted = sljit_emit_cmp(c, SLJIT_SIG_GREATER_EQUAL | SLJIT_32, SLJIT_MEM1(SLJIT_R0), index,
                                   SLJIT_MEM1(SLJIT_R1), (sljit_sw)offsetof(List, length));
    } else {
        exhausted = sljit_emit_cmp(c, SLJIT_SIG_GREATER_EQUAL | SLJIT_32, SLJIT_MEM1(SLJIT_R0), index,
                                   SLJIT_MEM1(SLJIT_R0), ud + (sljit_sw)offsetof(tuple_iterator, length));
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0), ud + (sljit_sw)offsetof(tuple_iterator, p));
    }
    /* R1 = items; advance the index, then address the item it pointed at. */
    sljit_emit_op2(c, SLJIT_ADD32, SLJIT_MEM1(SLJIT_R0), index, SLJIT_MEM1(SLJIT_R0), index, SLJIT_IMM, 1);
    sljit_emit_op1(c, SLJIT_MOV_S32, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_R0), index);
    if(list) {
        sljit_emit_op2(c, SLJIT_SUB, SLJIT_R0, 0, SLJIT_R0, 0, SLJIT_IMM, 1);
        if(!emit_list_value(out, a + 1u)) return false;
    } else {
        emit_value_index(c, SLJIT_R1, SLJIT_R1, 0, SLJIT_R0, 0);
        for(size_t i = 0; i < sizeof(py_TValue); i += sizeof(uint64_t)) {
            sljit_emit_op1(c,
                           SLJIT_MOV,
                           SLJIT_R0,
                           0,
                           SLJIT_MEM1(SLJIT_R1),
                           (sljit_sw)i - (sljit_sw)sizeof(py_TValue));
            sljit_emit_op1(c,
                           SLJIT_MOV,
                           SLJIT_MEM1(SLJIT_S0),
                           field_offset(a + 1u, i),
                           SLJIT_R0,
                           0);
        }
    }
    sljit_emit_op1(c, SLJIT_MOV, dst, dstw, SLJIT_IMM, 1);
    struct sljit_jump* next = sljit_emit_jump(c, SLJIT_JUMP);
    struct sljit_label* done = sljit_emit_label(c);
    sljit_emit_op1(c, SLJIT_MOV, dst, dstw, SLJIT_IMM, 0);
    struct sljit_label* after = sljit_emit_label(c);
    if(exhausted == NULL || next == NULL || done == NULL || after == NULL) return false;
    sljit_set_label(exhausted, done);
    sljit_set_label(next, after);
    return true;
}

static bool emit_region_iter_next(TinyJitEmitter* out, const JitLirFunction* lir, const JitLirInst* inst,
                                  int pc) {
    struct sljit_compiler* c = out->compiler;
    const unsigned a = inst->aux;
    sljit_s32 dst;
    sljit_sw dstw;
    if(inst->defs.count != 1 || a + 1u >= TINYJIT_MAX_REGS ||
       !lir_source(lir, jit_lir_inst_defs(lir, inst)[0], &dst, &dstw) || dst == SLJIT_IMM)
        return false;
    if(inst->imm.u32 == (uint32_t)RBC_FOR_LIST || inst->imm.u32 == (uint32_t)RBC_FOR_TUPLE)
        return emit_region_seq_next(out, a, inst->imm.u32 == (uint32_t)RBC_FOR_LIST, dst, dstw, pc);
    const sljit_sw ud = (sljit_sw)offsetof(PyObject, flex);
    const sljit_sw current = ud + (sljit_sw)offsetof(RangeIterator, current);
    const sljit_sw stop = ud + (sljit_sw)offsetof(RangeIterator, range.stop);
    const sljit_sw step = ud + (sljit_sw)offsetof(RangeIterator, range.step);
    sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0),
                   field_offset(a, offsetof(py_TValue, type)));
    emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, tp_range_iterator), pc);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0), field_offset(a, offsetof(py_TValue, _obj)));
    /* Userdata directly follows the header only when the object has no slots. */
    emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL | SLJIT_32, SLJIT_MEM1(SLJIT_R0),
                                        (sljit_sw)offsetof(PyObject, slots), SLJIT_IMM, 0), pc);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0), current);
    struct sljit_jump* descending = sljit_emit_cmp(c, SLJIT_SIG_LESS_EQUAL, SLJIT_MEM1(SLJIT_R0), step,
                                                   SLJIT_IMM, 0);
    struct sljit_jump* done_up = sljit_emit_cmp(c, SLJIT_SIG_GREATER_EQUAL, SLJIT_R1, 0,
                                                SLJIT_MEM1(SLJIT_R0), stop);
    struct sljit_jump* produce = sljit_emit_jump(c, SLJIT_JUMP);
    struct sljit_label* down = sljit_emit_label(c);
    struct sljit_jump* done_down = sljit_emit_cmp(c, SLJIT_SIG_LESS_EQUAL, SLJIT_R1, 0,
                                                  SLJIT_MEM1(SLJIT_R0), stop);
    struct sljit_label* value = sljit_emit_label(c);
    emit_store_int(c, a + 1u, SLJIT_R1, 0);
    emit_range_advance(c, SLJIT_R0, SLJIT_R1, current, stop, step);
    sljit_emit_op1(c, SLJIT_MOV, dst, dstw, SLJIT_IMM, 1);
    struct sljit_jump* next = sljit_emit_jump(c, SLJIT_JUMP);
    struct sljit_label* exhausted = sljit_emit_label(c);
    sljit_emit_op1(c, SLJIT_MOV, dst, dstw, SLJIT_IMM, 0);
    struct sljit_label* after = sljit_emit_label(c);
    if(descending == NULL || done_up == NULL || produce == NULL || down == NULL || done_down == NULL ||
       value == NULL || next == NULL || exhausted == NULL || after == NULL)
        return false;
    sljit_set_label(descending, down);
    sljit_set_label(produce, value);
    sljit_set_label(done_up, exhausted);
    sljit_set_label(done_down, exhausted);
    sljit_set_label(next, after);
    return true;
}

/* dst = sqrt(src), double precision, as one instruction (no SLJIT operation for it). */
static bool emit_fsqrt(struct sljit_compiler* c, sljit_s32 dst, sljit_s32 src) {
#if defined(SLJIT_CONFIG_ARM_64) && SLJIT_CONFIG_ARM_64
    const sljit_s32 d = sljit_get_register_index(SLJIT_FLOAT_REGISTER, dst);
    const sljit_s32 n = sljit_get_register_index(SLJIT_FLOAT_REGISTER, src);
    if(d < 0 || n < 0) return false;
    sljit_u32 fsqrt = 0x1E61C000u | ((sljit_u32)n << 5) | (sljit_u32)d; /* FSQRT Dd, Dn */
    return sljit_emit_op_custom(c, &fsqrt, 4) == SLJIT_SUCCESS;
#elif defined(SLJIT_CONFIG_X86_64) && SLJIT_CONFIG_X86_64
    const sljit_s32 d = sljit_get_register_index(SLJIT_FLOAT_REGISTER, dst);
    const sljit_s32 n = sljit_get_register_index(SLJIT_FLOAT_REGISTER, src);
    if(d < 0 || n < 0) return false;
    sljit_u8 code[5];
    sljit_u32 size = 0;
    code[size++] = 0xF2;
    if(d >= 8 || n >= 8) code[size++] = (sljit_u8)(0x40 | ((d >= 8) << 2) | (n >= 8));
    code[size++] = 0x0F;
    code[size++] = 0x51; /* SQRTSD xmm_d, xmm_n */
    code[size++] = (sljit_u8)(0xC0 | ((d & 7) << 3) | (n & 7));
    return sljit_emit_op_custom(c, code, size) == SLJIT_SUCCESS;
#else
    (void)c; (void)dst; (void)src;
    return false;
#endif
}

/*
 * POW_F64 marked by mark_pow_fast: the base is checked in range (else the
 * interpreter computes it), then the operations of dmath_pow's shortcut for
 * the exponent, in its order, with FR0/FR1 as temporaries.
 */
static bool emit_region_pow_fast(TinyJitEmitter* out, const JitLirFunction* lir, const JitLirInst* inst, int pc) {
    const JitLirOperand* defs = jit_lir_inst_defs(lir, inst);
    const JitLirOperand* uses = jit_lir_inst_uses(lir, inst);
    sljit_s32 x;
    sljit_sw xw;
    const sljit_s32 dst = lir_phys_reg(defs[0]);
    if(dst < 0 || !lir_source(lir, uses[0], &x, &xw)) return false;
    struct sljit_compiler* c = out->compiler;
    emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_MEM1(SLJIT_S1), RUN_FIELD(type_version),
                                        SLJIT_IMM, (sljit_sw)tinypy_current_vm->type_version), pc);
    sljit_emit_fop1(c, SLJIT_MOV_F64, SLJIT_FR1, 0, x, xw);
    sljit_emit_fset64(c, SLJIT_FR0, DMATH_POW_FAST_MIN);
    emit_guard_exit(out, sljit_emit_fcmp(c, SLJIT_UNORDERED_OR_LESS, SLJIT_FR1, 0, SLJIT_FR0, 0), pc);
    sljit_emit_fset64(c, SLJIT_FR0, DMATH_POW_FAST_MAX);
    emit_guard_exit(out, sljit_emit_fcmp(c, SLJIT_UNORDERED_OR_GREATER, SLJIT_FR1, 0, SLJIT_FR0, 0), pc);
    bool ok = true;
    switch(inst->imm.u32) {
        case 1u: /* 1.0 / (x * sqrt(x)) */
            ok = emit_fsqrt(c, SLJIT_FR0, SLJIT_FR1);
            sljit_emit_fop2(c, SLJIT_MUL_F64, SLJIT_FR0, 0, SLJIT_FR1, 0, SLJIT_FR0, 0);
            sljit_emit_fset64(c, SLJIT_FR1, 1.0);
            sljit_emit_fop2(c, SLJIT_DIV_F64, SLJIT_FR0, 0, SLJIT_FR1, 0, SLJIT_FR0, 0);
            break;
        case 2u: /* x * sqrt(x) */
            ok = emit_fsqrt(c, SLJIT_FR0, SLJIT_FR1);
            sljit_emit_fop2(c, SLJIT_MUL_F64, SLJIT_FR0, 0, SLJIT_FR1, 0, SLJIT_FR0, 0);
            break;
        case 3u: /* 1.0 / sqrt(x) */
            ok = emit_fsqrt(c, SLJIT_FR0, SLJIT_FR1);
            sljit_emit_fset64(c, SLJIT_FR1, 1.0);
            sljit_emit_fop2(c, SLJIT_DIV_F64, SLJIT_FR0, 0, SLJIT_FR1, 0, SLJIT_FR0, 0);
            break;
        case 4u: /* sqrt(x) */
            ok = emit_fsqrt(c, SLJIT_FR0, SLJIT_FR1);
            break;
        case 5u: /* x * x */
            sljit_emit_fop2(c, SLJIT_MUL_F64, SLJIT_FR0, 0, SLJIT_FR1, 0, SLJIT_FR1, 0);
            break;
        case 6u: /* 1.0 / (x * x) */
            sljit_emit_fop2(c, SLJIT_MUL_F64, SLJIT_FR0, 0, SLJIT_FR1, 0, SLJIT_FR1, 0);
            sljit_emit_fset64(c, SLJIT_FR1, 1.0);
            sljit_emit_fop2(c, SLJIT_DIV_F64, SLJIT_FR0, 0, SLJIT_FR1, 0, SLJIT_FR0, 0);
            break;
        case 7u: /* (x * x) * x */
            sljit_emit_fop2(c, SLJIT_MUL_F64, SLJIT_FR0, 0, SLJIT_FR1, 0, SLJIT_FR1, 0);
            sljit_emit_fop2(c, SLJIT_MUL_F64, SLJIT_FR0, 0, SLJIT_FR0, 0, SLJIT_FR1, 0);
            break;
        case 8u: /* 1.0 / x */
            sljit_emit_fset64(c, SLJIT_FR0, 1.0);
            sljit_emit_fop2(c, SLJIT_DIV_F64, SLJIT_FR0, 0, SLJIT_FR0, 0, SLJIT_FR1, 0);
            break;
        default: return false;
    }
    sljit_emit_fop1(c, SLJIT_MOV_F64, dst, 0, SLJIT_FR0, 0);
    return ok && !out->failed && sljit_get_compiler_error(c) == SLJIT_SUCCESS;
}

static bool emit_region_float_divmod(TinyJitEmitter* out, const JitLirFunction* lir,
                                     const JitLirInst* inst, int pc) {
    if(inst->defs.count != 1 || inst->uses.count != 2 ||
       (inst->aux3 != (uint32_t)JIT_OP_FLOORDIV_F64 && inst->aux3 != (uint32_t)JIT_OP_MOD_F64 &&
        inst->aux3 != (uint32_t)JIT_OP_POW_F64))
        return false;
    if(inst->aux3 == (uint32_t)JIT_OP_POW_F64 && inst->imm.u32 != 0) return emit_region_pow_fast(out, lir, inst, pc);

    const JitLirOperand* defs = jit_lir_inst_defs(lir, inst);
    const JitLirOperand* uses = jit_lir_inst_uses(lir, inst);
    sljit_s32 lhs, rhs;
    sljit_sw lhsw, rhsw;
    const sljit_s32 dst = lir_phys_reg(defs[0]);
    if(dst < 0 || !lir_source(lir, uses[0], &lhs, &lhsw) ||
       !lir_source(lir, uses[1], &rhs, &rhsw))
        return false;

    struct sljit_compiler* c = out->compiler;
    emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL,
                                        SLJIT_MEM1(SLJIT_S1), RUN_FIELD(type_version),
                                        SLJIT_IMM, (sljit_sw)tinypy_current_vm->type_version), pc);
    if(inst->aux3 != (uint32_t)JIT_OP_POW_F64) { /* x ** y never raises for floats */
        sljit_emit_fset64(c, SLJIT_FR0, 0.0);
        emit_guard_exit(out, sljit_emit_fcmp(c, SLJIT_ORDERED_EQUAL, rhs, rhsw, SLJIT_FR0, 0), pc);
    }
    sljit_emit_fop1(c, SLJIT_MOV_F64, SLJIT_FR0, 0, lhs, lhsw);
    sljit_emit_fop1(c, SLJIT_MOV_F64, SLJIT_FR1, 0, rhs, rhsw);
    sljit_emit_icall(c, SLJIT_CALL, SLJIT_ARGS2(F64, F64, F64), SLJIT_IMM,
                     inst->aux3 == (uint32_t)JIT_OP_MOD_F64   ? SLJIT_FUNC_ADDR(tinyjit_float_mod)
                     : inst->aux3 == (uint32_t)JIT_OP_POW_F64 ? SLJIT_FUNC_ADDR(tinyjit_float_pow)
                                                              : SLJIT_FUNC_ADDR(tinyjit_float_floor));
    sljit_emit_fop1(c, SLJIT_MOV_F64, dst, 0, SLJIT_FR0, 0);
    return sljit_get_compiler_error(c) == SLJIT_SUCCESS;
}

/*
 * GLOBAL_SLOT at a region entry: run->global_slots[k] = the slot of the
 * module namespace holding the name the global at PC `site` reads or writes.
 * The namespace is the one seen at compile time (checked by identity) and the
 * slot index comes from a global cell; the key check proves it still holds the
 * name. A failure refreshes the cells (the namespace may have been rehashed)
 * and resumes the interpreter at the entry, before anything happened.
 */
/* Keep `decl` alive while this code lives: code compiled from its body is
 * guarded by its identity. False when the code already holds too many. */
static bool region_hold_decl(TinyJitEmitter* out, FuncDecl* decl) {
    TinyJitCode* target = (TinyJitCode*)out->target;
    for(uint32_t i = 0; i < target->inlined_count; i++)
        if(target->inlined[i] == decl) return true;
    if(target->inlined_count >= TINYJIT_MAX_INLINED) return false;
    TINYPY_INCREF(decl);
    target->inlined[target->inlined_count++] = decl;
    return true;
}

/* The callee a region inlines at window start or CALL `pc`. */
static FuncDecl* region_inlined_decl(const TinyJitIsland* island, int pc) {
    if(island->inline_decls == NULL || pc < island->first_pc || pc >= island->last_pc) return NULL;
    return island->inline_decls[pc - island->first_pc];
}

static bool emit_region_global_slot(TinyJitEmitter* out, const TinyJitIsland* island, const JitLirInst* inst,
                                    int pc) {
    struct sljit_compiler* c = out->compiler;
    const unsigned k = inst->aux & 0xFFFFu;
    const bool nonlocal = ((inst->aux >> 16) & 1u) != 0;
    TinyJitCode* target = (TinyJitCode*)out->target;
    if(inst->defs.count != 0 || inst->uses.count != 0 || k >= TINYJIT_REGION_MAX_GLOBALS || target == NULL ||
       island->region == NULL)
        return false;
    const TinyRegionGlobal* global = &island->region->globals[k];
    FuncDecl* decl = global->decl;
    /* No room to keep the callee alive: this region never runs inlined code. */
    const bool held = decl == NULL || region_hold_decl(out, decl);
    NameDict* dict = global->dict;
    const py_Name name = global->name;
    if(dict == NULL) return false;
    TinyGlobalCell* cell = NULL;
    for(uint32_t i = 0; i < target->cell_count && cell == NULL; i++) {
        TinyGlobalCell* existing = &target->cells[i];
        if(existing->dict == dict && existing->name == name && !existing->builtin) cell = existing;
    }
    if(cell == NULL) {
        if(target->cell_count == TINYJIT_MAX_GLOBAL_CELLS) return false;
        cell = &target->cells[target->cell_count++];
        cell->dict = dict;
        cell->name = name;
        cell->builtin = false;
        cell->index = NameDict__find_index(dict, name);
        cell->version = dict->version;
    }
    struct sljit_jump* fails[10];
    int nfails = 0;
    if(!held) fails[nfails++] = sljit_emit_jump(c, SLJIT_JUMP);
    /* LOAD_NONLOCAL reads the module namespace only without a closure. */
    if(nonlocal)
        fails[nfails++] = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_MEM1(SLJIT_S1), RUN_FIELD(has_closure), SLJIT_IMM, 0);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_S1), RUN_FIELD(globals));
    fails[nfails++] = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R1, 0, SLJIT_IMM, (sljit_sw)(uintptr_t)dict);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM0(), (sljit_sw)(uintptr_t)&cell->index);
    fails[nfails++] = sljit_emit_cmp(c, SLJIT_GREATER_EQUAL | SLJIT_32, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_R1),
                                     (sljit_sw)offsetof(NameDict, capacity));
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R1), (sljit_sw)offsetof(NameDict, items));
    sljit_emit_op2(c, SLJIT_MUL, SLJIT_R0, 0, SLJIT_R0, 0, SLJIT_IMM, (sljit_sw)sizeof(NameDict_KV));
    sljit_emit_op2(c, SLJIT_ADD, SLJIT_R0, 0, SLJIT_R0, 0, SLJIT_R1, 0);
    fails[nfails++] = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_MEM1(SLJIT_R0), (sljit_sw)offsetof(NameDict_KV, key),
                                     SLJIT_IMM, (sljit_sw)(uintptr_t)name);
    if(decl != NULL) {
        /* The function whose calls are inlined (as the interpreter's call IC
         * checks it: a Python function of that declaration). */
        const sljit_sw value = (sljit_sw)offsetof(NameDict_KV, value);
        const sljit_sw fn = (sljit_sw)offsetof(PyObject, flex);
        sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0), value + (sljit_sw)offsetof(py_TValue, type));
        fails[nfails++] = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R1, 0, SLJIT_IMM, tp_function);
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0), value + (sljit_sw)offsetof(py_TValue, _obj));
        fails[nfails++] = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_MEM1(SLJIT_R1), fn + (sljit_sw)offsetof(Function, decl),
                                         SLJIT_IMM, (sljit_sw)(uintptr_t)decl);
        fails[nfails++] = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_MEM1(SLJIT_R1), fn + (sljit_sw)offsetof(Function, cfunc),
                                         SLJIT_IMM, 0);
    }
    if(global->klass != 0) {
        /* The class whose instances are constructed: a type object of that type
         * (py_totype: its userdata is the py_TypeInfo). */
        const sljit_sw value = (sljit_sw)offsetof(NameDict_KV, value);
        sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0), value + (sljit_sw)offsetof(py_TValue, type));
        fails[nfails++] = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R1, 0, SLJIT_IMM, tp_type);
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0), value + (sljit_sw)offsetof(py_TValue, _obj));
        fails[nfails++] = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R1, 0, SLJIT_IMM,
                                         (sljit_sw)(uintptr_t)tinypy_typeinfo(global->klass)->self._obj);
    }
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_MEM1(SLJIT_S1),
                   RUN_FIELD(global_slots) + (sljit_sw)(k * sizeof(NameDict_KV*)), SLJIT_R0, 0);
    struct sljit_jump* done = sljit_emit_jump(c, SLJIT_JUMP);
    struct sljit_label* failed = sljit_emit_label(c);
    for(int i = 0; i < nfails; i++) {
        if(fails[i] == NULL) return false;
        sljit_set_label(fails[i], failed);
    }
    /* Nothing is live across this exit: the entry has not loaded anything yet. */
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_IMM, (sljit_sw)(uintptr_t)target);
    sljit_emit_icall(c, SLJIT_CALL, SLJIT_ARGS1V(P), SLJIT_IMM, SLJIT_FUNC_ADDR(tinyjit_refresh_cells));
    emit_guard_exit(out, sljit_emit_jump(c, SLJIT_JUMP), pc);
    struct sljit_label* after = sljit_emit_label(c);
    if(done == NULL || failed == NULL || after == NULL) return false;
    sljit_set_label(done, after);
    return sljit_get_compiler_error(c) == SLJIT_SUCCESS;
}

/*
 * INLINE_CHECK at a region entry: inlined calls skip what a real call checks,
 * so the region only runs where such a call could not fail or be observed:
 * no tracing, room for one more frame (recursion depth and VM stack, as for
 * the largest inlined callee), no watchdog. None of it changes inside a region.
 */
static bool emit_region_inline_check(TinyJitEmitter* out, const JitLirInst* inst, int pc) {
    struct sljit_compiler* c = out->compiler;
    if(inst->defs.count != 0 || inst->uses.count != 0) return false;
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S1), RUN_FIELD(vm));
    emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_MEM1(SLJIT_R0), offsetof(VM, trace_info.func),
                                        SLJIT_IMM, 0), pc);
    sljit_emit_op1(c, SLJIT_MOV_S32, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0), offsetof(VM, recursion_depth));
    sljit_emit_op2(c, SLJIT_ADD, SLJIT_R1, 0, SLJIT_R1, 0, SLJIT_IMM, 1);
    emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_SIG_GREATER_EQUAL | SLJIT_32, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0),
                                        offsetof(VM, max_recursion_depth)), pc);
    sljit_emit_op2(c, SLJIT_ADD, SLJIT_R1, 0, SLJIT_S0, 0, SLJIT_IMM,
                   (sljit_sw)((out->code->nregs + 2 + inst->imm.u32) * sizeof(py_TValue)));
    emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_GREATER, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0), offsetof(VM, stack.end)),
                    pc);
#if TINYPY_ENABLE_WATCHDOG
    emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_MEM1(SLJIT_R0),
                                        offsetof(VM, watchdog_info.max_reset_time), SLJIT_IMM, 0), pc);
#endif
    /* An inlined call skips CALL's collection safepoint. A collection only
     * becomes due outside the region (code before an entry, holes) or through
     * its own allocations (which poll at backedges), so checking here keeps
     * the interpreter's safepoints: when one is due, it runs from the entry. */
    sljit_emit_op1(c, SLJIT_MOV_U8, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0), offsetof(VM, heap.gc_enabled));
    struct sljit_jump* disabled = sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R1, 0, SLJIT_IMM, 0);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0), offsetof(VM, heap.gc_counter));
    emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_GREATER_EQUAL, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0),
                                        offsetof(VM, heap.gc_threshold)), pc);
    struct sljit_label* done = sljit_emit_label(c);
    if(disabled == NULL || done == NULL) return false;
    sljit_set_label(disabled, done);
    return !out->failed && sljit_get_compiler_error(c) == SLJIT_SUCCESS;
}

static void emit_region_target(struct sljit_compiler* c, unsigned target, bool global, sljit_s32 scratch,
                               sljit_s32* base, sljit_sw* at);

/*
 * LOAD_FIELD: field plan `index` of the instance in register `reg`, which must
 * be of the plan's type with its shape (at its type_version, so no class
 * attribute shadows the field), holding a value of the expected type.
 */
static bool emit_region_load_field(TinyJitEmitter* out, const TinyJitIsland* island, const JitLirFunction* lir,
                                   const JitLirInst* inst, int pc) {
    struct sljit_compiler* c = out->compiler;
    const unsigned reg = inst->aux & 0xFFu;
    const bool global = (inst->aux & 0x100u) != 0;
    const uint32_t index = (uint32_t)(inst->imm.u64 & 0xFFFFFFFFu);
    const py_Type expected = (py_Type)((inst->imm.u64 >> 32) & 0xFFFFu);
    const bool checked = (inst->imm.u64 & TINYJIT_FIELD_CHECKED) != 0;
    /* No type and no result: an entry check of the object (region_entry_checks). */
    const bool check_only = inst->defs.count == 0 && expected == 0 && !checked;
    if((inst->defs.count != 1 && !check_only) || inst->uses.count != 0 || (global && reg >= TINYJIT_REGION_MAX_GLOBALS) ||
       island->region == NULL || index >= island->region->field_count)
        return false;
    const TinyRegionField* field = &island->region->fields[index];
    sljit_s32 dst = -1;
    bool fpr = false;
    if(!check_only) {
        const JitLirOperand def = jit_lir_inst_defs(lir, inst)[0];
        dst = lir_phys_reg(def);
        if(dst < 0) return false;
        fpr = preg_is_fpr(def.as.preg);
        /* An F64 reads a float (or an int, converted); a GPR any other type's payload
         * (an int, or an object pointer: a list field read by an inlined callee). */
        if(fpr ? expected != tp_float && expected != tp_int : expected == tp_float) return false;
    }
    sljit_s32 base;
    sljit_sw at;
    emit_region_target(c, reg, global, SLJIT_R0, &base, &at);
    if(!checked) {
        sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R1, 0, SLJIT_MEM1(base), at + (sljit_sw)offsetof(py_TValue, type));
        emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R1, 0, SLJIT_IMM, field->type), pc);
        emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_MEM1(SLJIT_S1), RUN_FIELD(type_version),
                                            SLJIT_IMM, (sljit_sw)field->version), pc);
        sljit_emit_op1(c, SLJIT_MOV_U8, SLJIT_R1, 0, SLJIT_MEM1(base), at + (sljit_sw)offsetof(py_TValue, is_ptr));
        emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R1, 0, SLJIT_IMM, 0), pc);
    }
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(base), at + (sljit_sw)offsetof(py_TValue, _obj));
    if(!checked)
        emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL | SLJIT_32, SLJIT_MEM1(SLJIT_R0),
                                            (sljit_sw)offsetof(PyObject, slots), SLJIT_IMM, TINYPY_OBJ_SHAPED_SLOTS), pc);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_R0), (sljit_sw)offsetof(PyObject, flex));
    if(!checked)
        emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_MEM1(SLJIT_R0), (sljit_sw)offsetof(ShapeStorage, shape),
                                            SLJIT_IMM, (sljit_sw)(uintptr_t)field->shape), pc);
    if(check_only) return !out->failed && sljit_get_compiler_error(c) == SLJIT_SUCCESS;
    const sljit_sw value = (sljit_sw)offsetof(ShapeStorage, values) + (sljit_sw)field->slot * (sljit_sw)sizeof(py_TValue);
    if(expected == 0) {
        /* No type: the slot's address, for ITEM_LOAD to copy (region_copy_field). */
        sljit_emit_op2(c, SLJIT_ADD, dst, 0, SLJIT_R0, 0, SLJIT_IMM, value);
        return !out->failed && sljit_get_compiler_error(c) == SLJIT_SUCCESS;
    }
    sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0), value + (sljit_sw)offsetof(py_TValue, type));
    emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R1, 0, SLJIT_IMM, expected), pc);
    if(fpr) {
        sljit_emit_fop1(c, expected == tp_int ? SLJIT_CONV_F64_FROM_SW : SLJIT_MOV_F64, dst, 0, SLJIT_MEM1(SLJIT_R0),
                        value + (sljit_sw)offsetof(py_TValue, _f64));
    } else {
        sljit_emit_op1(c, SLJIT_MOV, dst, 0, SLJIT_MEM1(SLJIT_R0), value + (sljit_sw)offsetof(py_TValue, _i64));
    }
    return !out->failed && sljit_get_compiler_error(c) == SLJIT_SUCCESS;
}

static bool native_construct(VM* vm, py_Type type, int argc, py_Ref argv);

/* The compiled code's index of a region's virtual plan (kept with the code:
 * exits build objects long after compilation), or -1. */
static int region_code_vplan(TinyJitEmitter* out, const TinyJitIsland* island, unsigned index) {
    TinyJitCode* target = (TinyJitCode*)out->target;
    if(target == NULL || island->region == NULL || index >= island->region->vplan_count) return -1;
    const TinyVirtualPlan* plan = &island->region->vplans[index];
    for(uint32_t i = 0; i < target->vplan_count; i++)
        if(target->vplans[i].type == plan->type && target->vplans[i].shape == plan->shape &&
           target->vplans[i].nfields == plan->nfields)
            return (int)i;
    if(target->vplan_count == TINYJIT_MAX_VPLANS) return -1;
    if(target->vplans == NULL) {
        target->vplans = malloc(sizeof(TinyVirtualPlan) * TINYJIT_MAX_VPLANS);
        if(target->vplans == NULL) return -1;
    }
    target->vplans[target->vplan_count] = *plan;
    return (int)target->vplan_count++;
}

/*
 * Build a region's virtual object: packed = code vplan | scratch base << 8 |
 * target << 16 | global << 24. Its fields are in run->construct_args from the
 * base on. Allocation never collects, so nothing moves meanwhile.
 */
static void SLJIT_FUNC tinyjit_region_materialize(TinyJitRun* run, sljit_sw packed) {
    const TinyVirtualPlan* plan = &run->compiled->vplans[packed & 0xFF];
    const py_TValue* fields = run->scratch + ((packed >> 8) & 0xFF);
    const unsigned target = (unsigned)((packed >> 16) & 0xFF);
    /* A carried object not reassigned since the loop began is still in memory. */
    if(((packed >> 25) & 1) && fields[plan->nfields]._i64 == 0) return;
    py_TValue object;
    if(plan->type == tp_list || plan->type == tp_tuple) {
        /* A list or tuple: its items in order (numbers: nothing to track). */
        if(plan->type == tp_list) {
            tinypy_list_from_values(&object, fields, plan->nfields);
        } else {
            py_Ref items = py_newtuple(&object, plan->nfields);
            for(int i = 0; i < plan->nfields; i++) items[i] = fields[i];
        }
        if((packed >> 24) & 1) run->global_slots[target]->value = object;
        else run->frame->locals[target] = object;
        return;
    }
    py_newobject(&object, plan->type, TINYPY_OBJ_SHAPED_SLOTS, 0);
    ShapeStorage* storage = ShapeObject__storage(object._obj);
    if(storage != NULL && storage->capacity >= plan->nfields) {
        storage->shape = plan->shape;
        for(int i = 0; i < plan->nfields; i++) storage->values[plan->slots[i]] = fields[i];
    } else {
        for(int i = 0; i < plan->nfields; i++) py_setdict(&object, plan->names[i], (py_Ref)&fields[i]);
    }
    if((packed >> 24) & 1) run->global_slots[target]->value = object;
    else run->frame->locals[target] = object;
}

static void emit_region_build_call(struct sljit_compiler* c, int plan, unsigned base, unsigned target, bool global,
                                   bool conditional) {
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_S1, 0);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_IMM,
                   (sljit_sw)((uint32_t)plan | (base << 8) | ((target & 0xFFu) << 16) | ((global ? 1u : 0u) << 24) |
                              ((conditional ? 1u : 0u) << 25)));
    sljit_emit_icall(c, SLJIT_CALL, SLJIT_ARGS2V(P, W), SLJIT_IMM, SLJIT_FUNC_ADDR(tinyjit_region_materialize));
}

/* The py_TValue of a register (S0) or global slot (through `scratch`) as [base + at]. */
static void emit_region_target(struct sljit_compiler* c, unsigned target, bool global, sljit_s32 scratch,
                               sljit_s32* base, sljit_sw* at) {
    if(global) {
        sljit_emit_op1(c, SLJIT_MOV, scratch, 0, SLJIT_MEM1(SLJIT_S1),
                       RUN_FIELD(global_slots) + (sljit_sw)(target * sizeof(NameDict_KV*)));
        *base = scratch;
        *at = (sljit_sw)offsetof(NameDict_KV, value);
    } else {
        *base = SLJIT_S0;
        *at = field_offset(target, 0);
    }
}

/* Copy one py_TValue between registers / global slots (R0, R1). */
static void emit_region_copy(struct sljit_compiler* c, unsigned dst, bool dst_global, unsigned src, bool src_global) {
    sljit_s32 db, sb;
    sljit_sw dw, sw;
    emit_region_target(c, src, src_global, SLJIT_R1, &sb, &sw);
    emit_region_target(c, dst, dst_global, SLJIT_R0, &db, &dw);
    for(size_t i = 0; i < sizeof(py_TValue); i += sizeof(uint64_t))
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_MEM1(db), dw + (sljit_sw)i, SLJIT_MEM1(sb), sw + (sljit_sw)i);
}

/* MATERIALIZE: the fields into the scratch area, then the object into its target. */
static bool emit_region_materialize(TinyJitEmitter* out, const TinyJitIsland* island, const JitLirFunction* lir,
                                    const JitLirInst* inst) {
    struct sljit_compiler* c = out->compiler;
    const int plan = region_code_vplan(out, island, inst->imm.u32);
    if(plan < 0 || inst->defs.count != 0 || inst->uses.count > TINYJIT_REGION_SCRATCH) return false;
    const JitLirOperand* uses = jit_lir_inst_uses(lir, inst);
    /* R0 = run->scratch (the writes use only FR0 besides). */
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S1), RUN_FIELD(scratch));
    for(uint32_t i = 0; i < inst->uses.count; i++) {
        const unsigned kind = uses[i].type.representation == JIT_TYPE_F64 ? 2u
                              : uses[i].type.representation == JIT_TYPE_BOOL ? 1u : 0u;
        if(!emit_value_write(out, lir, uses[i], SLJIT_R0, (sljit_sw)(i * sizeof(py_TValue)), kind)) return false;
    }
    emit_region_build_call(c, plan, 0, inst->aux & 0xFFu, (inst->aux & 0x100u) != 0, (inst->aux & 0x200u) != 0);
    return sljit_get_compiler_error(c) == SLJIT_SUCCESS;
}

/* CONSTRUCT's call: packed = type | argc << 16 | register << 24. Returns 0
 * when native_construct() declines (the class changed): nothing happened. */
static sljit_sw SLJIT_FUNC tinyjit_region_construct(TinyJitRun* run, sljit_sw packed) {
    const py_Type type = (py_Type)(packed & 0xFFFF);
    const int argc = (int)((packed >> 16) & 0xFF);
    const unsigned dst = (unsigned)((packed >> 24) & 0xFF);
    VM* vm = run->vm;
    if(!native_construct(vm, type, argc, run->construct_args)) return 0;
    run->frame->locals[dst] = vm->last_retval;
    return 1;
}

/* CONSTRUCT: the arguments into run->construct_args, then the instance. */
static bool emit_region_construct(TinyJitEmitter* out, const TinyJitIsland* island, const JitLirFunction* lir,
                                  const JitLirInst* inst, int pc) {
    struct sljit_compiler* c = out->compiler;
    const uint32_t index = inst->imm.u32;
    if(inst->defs.count != 0 || island->region == NULL || index >= island->region->construct_count) return false;
    const TinyRegionConstruct* plan = &island->region->constructs[index];
    const JitLirOperand* uses = jit_lir_inst_uses(lir, inst);
    uint32_t used = 0;
    for(unsigned i = 0; i < plan->argc; i++) {
        const sljit_sw at = RUN_FIELD(construct_args) + (sljit_sw)(i * sizeof(py_TValue));
        if(plan->copy[i] != 0xFF) {
            for(size_t w = 0; w < sizeof(py_TValue); w += sizeof(uint64_t)) {
                sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0), field_offset(plan->copy[i], w));
                sljit_emit_op1(c, SLJIT_MOV, SLJIT_MEM1(SLJIT_S1), at + (sljit_sw)w, SLJIT_R0, 0);
            }
            continue;
        }
        if(used >= inst->uses.count) return false;
        const JitLirOperand value = uses[used++];
        const unsigned kind = value.type.representation == JIT_TYPE_F64 ? 2u
                              : value.type.representation == JIT_TYPE_BOOL ? 1u : 0u;
        if(!emit_value_write(out, lir, value, SLJIT_S1, at, kind)) return false;
    }
    if(used != inst->uses.count) return false;
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_S1, 0);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_IMM,
                   (sljit_sw)((uint32_t)(uint16_t)plan->type | ((uint32_t)plan->argc << 16) | ((uint32_t)plan->dst << 24)));
    sljit_emit_icall(c, SLJIT_CALL, SLJIT_ARGS2(W, P, W), SLJIT_IMM, SLJIT_FUNC_ADDR(tinyjit_region_construct));
    emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, 0), pc);
    return !out->failed && sljit_get_compiler_error(c) == SLJIT_SUCCESS;
}

/*
 * CHECK_METHOD: the method LOAD_METHOD at `site` binds on register `reg` is
 * still the inlined one: the receiver has the type cached at compile time, no
 * class changed since (type_version), and its instance attributes cannot
 * shadow the method (no namespace, or the shape the site's cache accepted for
 * that type and version, as emit_load_method() checks).
 */
/* R1 = (op) a field of the receiver: register `reg`, or global slot k when
 * reg is 0x100 | k (its slot pointer is loaded into R1 first). */
static void emit_receiver_load(struct sljit_compiler* c, sljit_s32 op, unsigned reg, size_t field) {
    if(reg & 0x100u) {
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_S1),
                       RUN_FIELD(global_slots) + (sljit_sw)((reg & 0xFFu) * sizeof(NameDict_KV*)));
        sljit_emit_op1(c, op, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R1), (sljit_sw)(offsetof(NameDict_KV, value) + field));
    } else {
        sljit_emit_op1(c, op, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_S0), field_offset(reg, field));
    }
}

static bool emit_region_check_method(TinyJitEmitter* out, const TinyJitIsland* island, const JitLirInst* inst,
                                     int pc) {
    struct sljit_compiler* c = out->compiler;
    const unsigned reg = inst->aux;
    const int site = (int)inst->imm.u32;
    const bool global = (reg & 0x100u) != 0;
    if(inst->defs.count != 0 || inst->uses.count != 0 || (global ? (reg & 0xFFu) >= TINYJIT_REGION_MAX_GLOBALS || reg > 0x1FFu
                                                                  : reg >= TINYJIT_MAX_REGS) ||
       site < 0 || site >= out->code->code.length)
        return false;
    FuncDecl* decl = region_inlined_decl(island, site);
    const uint16_t index = site_cache_index(out->code, site);
    if(decl == NULL || index == REG_IC_NONE || index >= (uint32_t)out->code->inline_caches.length) return false;
    const RegInlineCache* cache = c11__at(RegInlineCache, &out->code->inline_caches, index);
    if(cache->kind != REG_IC_KIND_METHOD || cache->variant != REG_METHOD_CACHE_BIND_SELF) return false;
    const py_Type type = cache->type;
    const uint64_t version = cache->version0;
    if(!region_hold_decl(out, decl)) {
        emit_guard_exit(out, sljit_emit_jump(c, SLJIT_JUMP), pc);
        return !out->failed;
    }
    emit_receiver_load(c, SLJIT_MOV_S16, reg, offsetof(py_TValue, type));
    emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R1, 0, SLJIT_IMM, type), pc);
    emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_MEM1(SLJIT_S1), RUN_FIELD(type_version),
                                        SLJIT_IMM, (sljit_sw)version), pc);
    emit_receiver_load(c, SLJIT_MOV_U8, reg, offsetof(py_TValue, is_ptr));
    struct sljit_jump* scalar = sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R1, 0, SLJIT_IMM, 0);
    emit_receiver_load(c, SLJIT_MOV, reg, offsetof(py_TValue, _obj));
    struct sljit_jump* no_namespace = sljit_emit_cmp(c, SLJIT_SIG_GREATER_EQUAL | SLJIT_32, SLJIT_MEM1(SLJIT_R1),
                                                     (sljit_sw)offsetof(PyObject, slots), SLJIT_IMM, 0);
    emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL | SLJIT_32, SLJIT_MEM1(SLJIT_R1),
                                        (sljit_sw)offsetof(PyObject, slots), SLJIT_IMM, TINYPY_OBJ_SHAPED_SLOTS), pc);
    /* The site's cache must still describe this type and version for its shape to apply. */
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S1), RUN_FIELD(caches));
    sljit_emit_op2(c, SLJIT_ADD, SLJIT_R0, 0, SLJIT_R0, 0, SLJIT_IMM, (sljit_sw)index * (sljit_sw)sizeof(RegInlineCache));
    emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_MEM1(SLJIT_R0), IC_FIELD(version0),
                                        SLJIT_IMM, (sljit_sw)version), pc);
    sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0), IC_FIELD(type));
    emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R1, 0, SLJIT_IMM, type), pc);
    sljit_emit_op1(c, SLJIT_MOV_U8, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0), IC_FIELD(kind));
    emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R1, 0, SLJIT_IMM, REG_IC_KIND_METHOD), pc);
    sljit_emit_op1(c, SLJIT_MOV_U8, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0), IC_FIELD(variant));
    emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R1, 0, SLJIT_IMM, REG_METHOD_CACHE_BIND_SELF), pc);
    emit_receiver_load(c, SLJIT_MOV, reg, offsetof(py_TValue, _obj));
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R1), (sljit_sw)offsetof(PyObject, flex));
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R1), (sljit_sw)offsetof(ShapeStorage, shape));
    emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0), IC_FIELD(guard0)), pc);
    struct sljit_label* bound = sljit_emit_label(c);
    if(scalar == NULL || no_namespace == NULL || bound == NULL) return false;
    sljit_set_label(scalar, bound);
    sljit_set_label(no_namespace, bound);
    return !out->failed && sljit_get_compiler_error(c) == SLJIT_SUCCESS;
}

/*
 * LOAD_SLOT: the payload of global slot k, which must hold the expected type
 * (an int may convert to F64), or one of its raw words (TINYJIT_RAW_WORD0/1:
 * a global carried raw, unchecked).
 */
static bool emit_region_load_slot(TinyJitEmitter* out, const JitLirFunction* lir, const JitLirInst* inst, int pc) {
    struct sljit_compiler* c = out->compiler;
    const uint32_t expected = inst->imm.u32;
    if(expected == TINYJIT_COPY_SLOT) {
        const unsigned slot = inst->aux & 0xFFu, reg = inst->aux >> 8;
        if(inst->defs.count != 0 || inst->uses.count != 0 || slot >= TINYJIT_REGION_MAX_GLOBALS ||
           reg >= TINYJIT_MAX_REGS)
            return false;
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_S1),
                       RUN_FIELD(global_slots) + (sljit_sw)(slot * sizeof(NameDict_KV*)));
        for(size_t i = 0; i < sizeof(py_TValue); i += sizeof(uint64_t)) {
            sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_R1), (sljit_sw)(offsetof(NameDict_KV, value) + i));
            sljit_emit_op1(c, SLJIT_MOV, SLJIT_MEM1(SLJIT_S0), field_offset(reg, i), SLJIT_R0, 0);
        }
        return sljit_get_compiler_error(c) == SLJIT_SUCCESS;
    }
    const unsigned k = inst->aux;
    const bool raw = expected == TINYJIT_RAW_WORD0 || expected == TINYJIT_RAW_WORD1;
    if(inst->defs.count != 1 || inst->uses.count != 0 || k >= TINYJIT_REGION_MAX_GLOBALS ||
       (!raw && expected != (uint32_t)tp_int && expected != (uint32_t)tp_float))
        return false;
    const JitLirOperand def = jit_lir_inst_defs(lir, inst)[0];
    const sljit_s32 dst = lir_phys_reg(def);
    if(dst < 0) return false;
    const bool fpr = preg_is_fpr(def.as.preg);
    if(expected == (uint32_t)tp_float && !fpr) return false;
    const sljit_sw value = (sljit_sw)offsetof(NameDict_KV, value);
    emit_global_slot_address(c, k);
    if(raw) {
        const sljit_sw at = value + (expected == TINYJIT_RAW_WORD0 ? 0 : (sljit_sw)offsetof(py_TValue, _i64));
        if(fpr) sljit_emit_fop1(c, SLJIT_MOV_F64, dst, 0, SLJIT_MEM1(SLJIT_R0), at);
        else sljit_emit_op1(c, SLJIT_MOV, dst, 0, SLJIT_MEM1(SLJIT_R0), at);
        return sljit_get_compiler_error(c) == SLJIT_SUCCESS;
    }
    sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0), value + (sljit_sw)offsetof(py_TValue, type));
    emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R1, 0, SLJIT_IMM, (sljit_sw)expected), pc);
    if(fpr) {
        sljit_emit_fop1(c, expected == (uint32_t)tp_int ? SLJIT_CONV_F64_FROM_SW : SLJIT_MOV_F64, dst, 0,
                        SLJIT_MEM1(SLJIT_R0), value + (sljit_sw)offsetof(py_TValue, _f64));
    } else {
        sljit_emit_op1(c, SLJIT_MOV, dst, 0, SLJIT_MEM1(SLJIT_R0), value + (sljit_sw)offsetof(py_TValue, _i64));
    }
    return sljit_get_compiler_error(c) == SLJIT_SUCCESS;
}

/*
 * STORE_SLOT: rebind global slot k (kinds of emit_value_write(), or 3: copy
 * register imm >> 8). The module namespace is rescanned by the collector
 * (TINYPY_GC_RESCAN), so its slots need no write barrier.
 */
static bool emit_region_store_slot(TinyJitEmitter* out, const JitLirFunction* lir, const JitLirInst* inst) {
    struct sljit_compiler* c = out->compiler;
    const unsigned k = inst->aux;
    const unsigned kind = inst->imm.u32 & 0xFFu;
    if(k >= TINYJIT_REGION_MAX_GLOBALS || kind > 7u || inst->defs.count != 0 ||
       inst->uses.count != (kind == 3u || kind == 7u ? 0u : 1u))
        return false;
    const sljit_sw value = (sljit_sw)offsetof(NameDict_KV, value);
    if(kind == 7u) {
        /* A copy of another global slot (a virtual object's alias). */
        if((inst->imm.u32 >> 8) >= TINYJIT_REGION_MAX_GLOBALS) return false;
        emit_region_copy(c, k, true, inst->imm.u32 >> 8, true);
        return sljit_get_compiler_error(c) == SLJIT_SUCCESS;
    }
    emit_global_slot_address(c, k);
    if(kind == 3u) {
        const unsigned reg = inst->imm.u32 >> 8;
        if(reg >= TINYJIT_MAX_REGS) return false;
        for(size_t i = 0; i < sizeof(py_TValue); i += sizeof(uint64_t)) {
            sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_S0), field_offset(reg, i));
            sljit_emit_op1(c, SLJIT_MOV, SLJIT_MEM1(SLJIT_R0), value + (sljit_sw)i, SLJIT_R1, 0);
        }
        return sljit_get_compiler_error(c) == SLJIT_SUCCESS;
    }
    return emit_value_write(out, lir, jit_lir_inst_uses(lir, inst)[0], SLJIT_R0, value, kind) &&
           sljit_get_compiler_error(c) == SLJIT_SUCCESS;
}
/* RangeIterator fields RANGE_LOAD reads (0 current, 1 stop, 2 step). */
static sljit_sw range_field_offset(uint32_t field) {
    const sljit_sw ud = (sljit_sw)offsetof(PyObject, flex);
    return ud + (sljit_sw)(field == 0 ? offsetof(RangeIterator, current)
                           : field == 1 ? offsetof(RangeIterator, range.stop)
                                        : offsetof(RangeIterator, range.step));
}

/*
 * dst = how many values the range iterator at R0 has left, as an unsigned
 * count (FOR_RANGE's test: cur < stop going up, cur > stop going down):
 * (span - 1) / |step| + 1 with span = |stop - cur| in unsigned arithmetic.
 * Only R0/R1 are clobbered (the division uses just them).
 */
static void emit_range_count(struct sljit_compiler* c, sljit_s32 dst) {
    const sljit_sw cur = range_field_offset(0), stop = range_field_offset(1), step = range_field_offset(2);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0), step);
    sljit_emit_op1(c, SLJIT_MOV, dst, 0, SLJIT_MEM1(SLJIT_R0), cur);
    struct sljit_jump* down = sljit_emit_cmp(c, SLJIT_SIG_LESS_EQUAL, SLJIT_R1, 0, SLJIT_IMM, 0);
    /* Going up: none left once cur >= stop. */
    struct sljit_jump* none_up = sljit_emit_cmp(c, SLJIT_SIG_GREATER_EQUAL, dst, 0, SLJIT_MEM1(SLJIT_R0), stop);
    sljit_emit_op2(c, SLJIT_SUB, dst, 0, SLJIT_MEM1(SLJIT_R0), stop, dst, 0);
    struct sljit_jump* divide = sljit_emit_jump(c, SLJIT_JUMP);
    /* Going down: none left once cur <= stop; the stride is -step. */
    struct sljit_label* down_label = sljit_emit_label(c);
    struct sljit_jump* none_down = sljit_emit_cmp(c, SLJIT_SIG_LESS_EQUAL, dst, 0, SLJIT_MEM1(SLJIT_R0), stop);
    sljit_emit_op2(c, SLJIT_SUB, dst, 0, dst, 0, SLJIT_MEM1(SLJIT_R0), stop);
    sljit_emit_op2(c, SLJIT_SUB, SLJIT_R1, 0, SLJIT_IMM, 0, SLJIT_R1, 0);
    struct sljit_label* divide_label = sljit_emit_label(c);
    sljit_emit_op2(c, SLJIT_SUB, SLJIT_R0, 0, dst, 0, SLJIT_IMM, 1);
    sljit_emit_op0(c, SLJIT_DIV_UW);
    sljit_emit_op2(c, SLJIT_ADD, dst, 0, SLJIT_R0, 0, SLJIT_IMM, 1);
    struct sljit_jump* done = sljit_emit_jump(c, SLJIT_JUMP);
    struct sljit_label* none_label = sljit_emit_label(c);
    sljit_emit_op1(c, SLJIT_MOV, dst, 0, SLJIT_IMM, 0);
    struct sljit_label* done_label = sljit_emit_label(c);
    if(down == NULL || none_up == NULL || divide == NULL || down_label == NULL || none_down == NULL ||
       divide_label == NULL || done == NULL || none_label == NULL || done_label == NULL)
        return;
    sljit_set_label(down, down_label);
    sljit_set_label(divide, divide_label);
    sljit_set_label(none_up, none_label);
    sljit_set_label(none_down, none_label);
    sljit_set_label(done, done_label);
}

/*
 * RANGE_LOAD: a field of the range iterator in register aux, or (imm 3) the
 * count of values it has left. Each load checks the register (entries only:
 * the loop never writes it), so none reads an object of another layout
 * whatever order they end up in.
 */
static bool emit_region_range_load(TinyJitEmitter* out, const JitLirFunction* lir, const JitLirInst* inst, int pc) {
    struct sljit_compiler* c = out->compiler;
    const unsigned a = inst->aux;
    const uint32_t field = inst->imm.u32 & 0xFFu, kind = (inst->imm.u32 >> 8) & 0xFFu;
    if(inst->defs.count != 1 || inst->uses.count != 0 || a >= TINYJIT_MAX_REGS || field > 3u || field == 1u ||
       kind > RANGE_ITER_ITEMS)
        return false;
    const sljit_s32 dst = lir_phys_reg(jit_lir_inst_defs(lir, inst)[0]);
    if(dst < 0) return false;
    const bool dict = kind == RANGE_ITER_DICT || kind == RANGE_ITER_ITEMS;
    const py_Type type = kind == RANGE_ITER_LIST    ? tp_list_iterator
                         : kind == RANGE_ITER_TUPLE ? tp_tuple_iterator
                         : dict                     ? tp_dict_iterator
                                                    : tp_range_iterator;
    sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0), field_offset(a, offsetof(py_TValue, type)));
    emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, type), pc);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0), field_offset(a, offsetof(py_TValue, _obj)));
    /* Userdata directly follows the header (range: no slots; other iterators: one). */
    emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL | SLJIT_32, SLJIT_MEM1(SLJIT_R0),
                                        (sljit_sw)offsetof(PyObject, slots), SLJIT_IMM,
                                        kind == RANGE_ITER_RANGE ? 0 : 1), pc);
    if(dict) {
        /* 0: the entry pointer, once the dict is checked unchanged since the
         * iterator began (as each interpreter step does: the whole Dict against
         * its backup); 2: the offset of what is yielded (key or value; items:
         * both, 0); 3: the end. */
        const sljit_sw ud = TINYJIT_SEQ_ITER_UD;
        if(field == 0) {
            sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0), ud + (sljit_sw)offsetof(DictIterator, dict));
            emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R1, 0, SLJIT_IMM, 0), pc);
            const sljit_sw backup = ud + (sljit_sw)offsetof(DictIterator, dict_backup);
            size_t i = 0;
            for(; i + 8 <= sizeof(Dict); i += 8) {
                sljit_emit_op1(c, SLJIT_MOV, dst, 0, SLJIT_MEM1(SLJIT_R1), (sljit_sw)i);
                emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, dst, 0, SLJIT_MEM1(SLJIT_R0), backup + (sljit_sw)i),
                                pc);
            }
            for(; i + 4 <= sizeof(Dict); i += 4) {
                sljit_emit_op1(c, SLJIT_MOV_U32, dst, 0, SLJIT_MEM1(SLJIT_R1), (sljit_sw)i);
                emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL | SLJIT_32, dst, 0, SLJIT_MEM1(SLJIT_R0),
                                                    backup + (sljit_sw)i),
                                pc);
            }
            sljit_emit_op1(c, SLJIT_MOV, dst, 0, SLJIT_MEM1(SLJIT_R0), ud + (sljit_sw)offsetof(DictIterator, curr));
        } else if(field == 3) {
            sljit_emit_op1(c, SLJIT_MOV, dst, 0, SLJIT_MEM1(SLJIT_R0), ud + (sljit_sw)offsetof(DictIterator, end));
        } else {
            sljit_emit_op1(c, SLJIT_MOV_S32, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0), ud + (sljit_sw)offsetof(DictIterator, mode));
            if(kind == RANGE_ITER_ITEMS) {
                emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R1, 0, SLJIT_IMM, 2), pc);
                sljit_emit_op1(c, SLJIT_MOV, dst, 0, SLJIT_IMM, 0);
            } else {
                /* Only keys/values: items (a pair per step) is the interpreter's. */
                emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_GREATER, SLJIT_R1, 0, SLJIT_IMM, 1), pc);
                sljit_emit_op1(c, SLJIT_MOV, dst, 0, SLJIT_IMM, (sljit_sw)offsetof(DictEntry, key));
                struct sljit_jump* keys = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R1, 0, SLJIT_IMM, 1);
                sljit_emit_op1(c, SLJIT_MOV, dst, 0, SLJIT_IMM, (sljit_sw)offsetof(DictEntry, val));
                struct sljit_label* done = sljit_emit_label(c);
                if(keys == NULL || done == NULL) return false;
                sljit_set_label(keys, done);
            }
        }
        return !out->failed && sljit_get_compiler_error(c) == SLJIT_SUCCESS;
    }
    if(kind != RANGE_ITER_RANGE) {
        /* 0: the index, 2: the items, 3: the length. */
        const sljit_sw ud = TINYJIT_SEQ_ITER_UD;
        if(kind == RANGE_ITER_LIST) {
            if(field == 0) {
                sljit_emit_op1(c, SLJIT_MOV_S32, dst, 0, SLJIT_MEM1(SLJIT_R0), ud + (sljit_sw)offsetof(list_iterator, index));
            } else {
                sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_R0), ud + (sljit_sw)offsetof(list_iterator, vec));
                sljit_emit_op1(c,
                               SLJIT_MOV_S16,
                               SLJIT_R1,
                               0,
                               SLJIT_MEM1(SLJIT_R0),
                               offsetof(List, item_type));
                emit_guard_exit(out,
                                sljit_emit_cmp(c,
                                               SLJIT_NOT_EQUAL,
                                               SLJIT_R1,
                                               0,
                                               SLJIT_IMM,
                                               item_storage_type(inst->imm.u32)),
                                pc);
                if(field == 2) sljit_emit_op1(c, SLJIT_MOV, dst, 0, SLJIT_MEM1(SLJIT_R0), (sljit_sw)offsetof(List, data));
                else sljit_emit_op1(c, SLJIT_MOV_S32, dst, 0, SLJIT_MEM1(SLJIT_R0), (sljit_sw)offsetof(List, length));
            }
        } else {
            const size_t at = field == 0 ? offsetof(tuple_iterator, index)
                              : field == 2 ? offsetof(tuple_iterator, p) : offsetof(tuple_iterator, length);
            sljit_emit_op1(c, field == 2 ? SLJIT_MOV : SLJIT_MOV_S32, dst, 0, SLJIT_MEM1(SLJIT_R0), ud + (sljit_sw)at);
        }
        return !out->failed && sljit_get_compiler_error(c) == SLJIT_SUCCESS;
    }
    if(field == 3u) {
        emit_range_count(c, dst);
    } else {
        sljit_emit_op1(c, SLJIT_MOV, dst, 0, SLJIT_MEM1(SLJIT_R0), range_field_offset(field));
    }
    return sljit_get_compiler_error(c) == SLJIT_SUCCESS;
}

/*
 * RANGE_BOUND: the range loop heading the region yields only values within
 * 2^k (bit 8: within [0, 2^k)), or the entry is left for the interpreter
 * (operands: current, step, count as RANGE_LOAD gave them). With count < 2^k
 * and |step| < 2^k the product fits comfortably for k <= 30.
 */
static bool emit_region_range_bound(TinyJitEmitter* out, const JitLirFunction* lir, const JitLirInst* inst, int pc) {
    struct sljit_compiler* c = out->compiler;
    const unsigned k = inst->imm.u32 & 0xFFu;
    const bool nonneg = (inst->imm.u32 & 0x100u) != 0;
    if(inst->defs.count != 0 || inst->uses.count != 3 || k < 8 || k > 30) return false;
    const JitLirOperand* uses = jit_lir_inst_uses(lir, inst);
    sljit_s32 cur, step, count;
    sljit_sw curw, stepw, countw;
    if(!lir_source(lir, uses[0], &cur, &curw) || !lir_source(lir, uses[1], &step, &stepw) ||
       !lir_source(lir, uses[2], &count, &countw))
        return false;
    const sljit_sw bound = (sljit_sw)1 << k;
    emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_GREATER_EQUAL, count, countw, SLJIT_IMM, bound), pc);
    if(nonneg) {
        emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_SIG_LESS_EQUAL, step, stepw, SLJIT_IMM, 0), pc);
        emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_SIG_GREATER_EQUAL, step, stepw, SLJIT_IMM, bound), pc);
        emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_SIG_LESS, cur, curw, SLJIT_IMM, 0), pc);
    } else {
        sljit_emit_op2(c, SLJIT_ADD, SLJIT_R0, 0, step, stepw, SLJIT_IMM, bound);
        emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_GREATER_EQUAL, SLJIT_R0, 0, SLJIT_IMM, 2 * bound), pc);
        sljit_emit_op2(c, SLJIT_ADD, SLJIT_R0, 0, cur, curw, SLJIT_IMM, bound);
        emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_GREATER_EQUAL, SLJIT_R0, 0, SLJIT_IMM, 2 * bound), pc);
    }
    /* One past the last value: current + count * step. */
    sljit_emit_op2(c, SLJIT_MUL, SLJIT_R1, 0, count, countw, step, stepw);
    sljit_emit_op2(c, SLJIT_ADD, SLJIT_R0, 0, cur, curw, SLJIT_R1, 0);
    if(nonneg) {
        emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_SIG_GREATER_EQUAL, SLJIT_R0, 0, SLJIT_IMM, bound), pc);
    } else {
        sljit_emit_op2(c, SLJIT_ADD, SLJIT_R0, 0, SLJIT_R0, 0, SLJIT_IMM, bound);
        emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_GREATER_EQUAL, SLJIT_R0, 0, SLJIT_IMM, 2 * bound), pc);
    }
    return !out->failed && sljit_get_compiler_error(c) == SLJIT_SUCCESS;
}

/* RANGE_VAR_SYNC: see JIT_OP_RANGE_VAR_SYNC. */
static bool emit_region_range_var_sync(TinyJitEmitter* out, const JitLirFunction* lir, const JitLirInst* inst) {
    struct sljit_compiler* c = out->compiler;
    const unsigned var = inst->aux & 0xFFu, reg = inst->aux >> 8;
    if(inst->defs.count != 0 || inst->uses.count != 2 || var >= TINYJIT_MAX_REGS || reg >= TINYJIT_MAX_REGS)
        return false;
    const JitLirOperand* uses = jit_lir_inst_uses(lir, inst);
    sljit_s32 cur, step;
    sljit_sw curw, stepw;
    if(!lir_source(lir, uses[0], &cur, &curw) || !lir_source(lir, uses[1], &step, &stepw)) return false;
    emit_receiver_load(c, SLJIT_MOV, reg, offsetof(py_TValue, _obj));
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R1), range_field_offset(0));
    struct sljit_jump* untouched = sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R1, 0, cur, curw);
    sljit_emit_op2(c, SLJIT_SUB, SLJIT_R0, 0, cur, curw, step, stepw);
    emit_store_int(c, var, SLJIT_R0, 0);
    struct sljit_label* done = sljit_emit_label(c);
    if(untouched == NULL || done == NULL) return false;
    sljit_set_label(untouched, done);
    return !out->failed && sljit_get_compiler_error(c) == SLJIT_SUCCESS;
}

/*
 * ITEM_ADDR: the address of the item a list/tuple index selects. The index
 * operand is read first (the result may share its register), then R1 holds
 * the container and the result its length, then its items.
 */
/* The container object of ITEM_DATA / ITEM_LENGTH in a register: the pointer
 * operand `object` itself when it is one, else loaded into R1. */
static sljit_s32 emit_item_container(struct sljit_compiler* c, bool pointer, sljit_s32 object, sljit_sw objectw,
                                     unsigned reg) {
    if(pointer && lir_is_gpr(object)) return object;
    if(pointer) sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, object, objectw);
    else emit_receiver_load(c, SLJIT_MOV, reg, offsetof(py_TValue, _obj));
    return SLJIT_R1;
}

/* ITEM_DATA: the container's checks (its exact type unless checked on entry,
 * the builtin __getitem__'s type version unless checked on entry, a list's
 * storage kind) and its items pointer. */
static bool emit_region_item_data(TinyJitEmitter* out, const JitLirFunction* lir, const JitLirInst* inst, int pc) {
    struct sljit_compiler* c = out->compiler;
    const unsigned reg = inst->aux;
    const py_Type type = (py_Type)(inst->imm.u32 & 0xFFFFu);
    const bool global = (reg & 0x100u) != 0;
    const bool pointer = (inst->imm.u32 & TINYJIT_ITEM_POINTER) != 0;
    if(inst->defs.count != 1 || inst->uses.count != (pointer ? 1u : 0u) || (type != tp_list && type != tp_tuple) ||
       (!pointer && (global ? (reg & 0xFFu) >= TINYJIT_REGION_MAX_GLOBALS || reg > 0x1FFu : reg >= TINYJIT_MAX_REGS)))
        return false;
    const sljit_s32 dst = lir_phys_reg(jit_lir_inst_defs(lir, inst)[0]);
    sljit_s32 object = 0;
    sljit_sw objectw = 0;
    if(dst < 0 || (pointer && !lir_source(lir, jit_lir_inst_uses(lir, inst)[0], &object, &objectw))) return false;
    if(!pointer && !(inst->imm.u32 & TINYJIT_ITEM_TYPE_CHECKED)) {
        emit_receiver_load(c, SLJIT_MOV_S16, reg, offsetof(py_TValue, type));
        emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R1, 0, SLJIT_IMM, type), pc);
    }
    if(!(inst->imm.u32 & TINYJIT_ITEM_VERSION_CHECKED))
        emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_MEM1(SLJIT_S1), RUN_FIELD(type_version),
                                            SLJIT_IMM, (sljit_sw)tinypy_current_vm->type_version), pc);
    const sljit_s32 obj = emit_item_container(c, pointer, object, objectw, reg);
    const sljit_sw ud = (sljit_sw)offsetof(PyObject, flex);
    if(type == tp_list) {
        const py_Type storage = item_storage_type(inst->imm.u32);
        sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R0, 0, SLJIT_MEM1(obj), ud + (sljit_sw)offsetof(List, item_type));
        emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, storage), pc);
        sljit_emit_op1(c, SLJIT_MOV, dst, 0, SLJIT_MEM1(obj), ud + (sljit_sw)offsetof(List, data));
    } else {
        sljit_emit_op2(c, SLJIT_ADD, dst, 0, obj, 0, SLJIT_IMM, ud);
    }
    return !out->failed && sljit_get_compiler_error(c) == SLJIT_SUCCESS;
}

/* UNPACK_CHECK (ir.h): register aux holds exactly the tuple or list the
 * immediate describes (type, storage, length), else the region exits; the
 * result is the items pointer. */
static bool emit_region_unpack_check(TinyJitEmitter* out, const JitLirFunction* lir, const JitLirInst* inst, int pc) {
    struct sljit_compiler* c = out->compiler;
    const unsigned reg = inst->aux;
    const py_Type type = (py_Type)(inst->imm.u32 & 0xFFFFu);
    const sljit_sw count = (sljit_sw)(inst->imm.u32 >> 24);
    const bool global = (reg & 0x100u) != 0;
    if(inst->defs.count != 1 || inst->uses.count != 0 || (type != tp_tuple && type != tp_list) ||
       (global ? (reg & 0xFFu) >= TINYJIT_REGION_MAX_GLOBALS || reg > 0x1FFu : reg >= TINYJIT_MAX_REGS))
        return false;
    const sljit_s32 dst = lir_phys_reg(jit_lir_inst_defs(lir, inst)[0]);
    if(dst < 0) return false;
    emit_receiver_load(c, SLJIT_MOV_S16, reg, offsetof(py_TValue, type));
    emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R1, 0, SLJIT_IMM, type), pc);
    emit_receiver_load(c, SLJIT_MOV, reg, offsetof(py_TValue, _obj));
    const sljit_sw ud = (sljit_sw)offsetof(PyObject, flex);
    if(type == tp_tuple) {
        emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL | SLJIT_32, SLJIT_MEM1(SLJIT_R1),
                                            (sljit_sw)offsetof(PyObject, slots), SLJIT_IMM, count), pc);
        sljit_emit_op2(c, SLJIT_ADD, dst, 0, SLJIT_R1, 0, SLJIT_IMM, ud);
    } else {
        emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL | SLJIT_32, SLJIT_MEM1(SLJIT_R1),
                                            ud + (sljit_sw)offsetof(List, length), SLJIT_IMM, count), pc);
        sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_R1), ud + (sljit_sw)offsetof(List, item_type));
        emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, item_storage_type(inst->imm.u32)), pc);
        sljit_emit_op1(c, SLJIT_MOV, dst, 0, SLJIT_MEM1(SLJIT_R1), ud + (sljit_sw)offsetof(List, data));
    }
    return !out->failed && sljit_get_compiler_error(c) == SLJIT_SUCCESS;
}

/* ITEM_LENGTH: the container's length (its checks ran in ITEM_DATA, operand 0). */
static bool emit_region_item_length(TinyJitEmitter* out, const JitLirFunction* lir, const JitLirInst* inst) {
    struct sljit_compiler* c = out->compiler;
    const unsigned reg = inst->aux;
    const py_Type type = (py_Type)(inst->imm.u32 & 0xFFFFu);
    const bool global = (reg & 0x100u) != 0;
    const bool pointer = (inst->imm.u32 & TINYJIT_ITEM_POINTER) != 0;
    if(inst->defs.count != 1 || inst->uses.count != (pointer ? 2u : 1u) || (type != tp_list && type != tp_tuple) ||
       (!pointer && (global ? (reg & 0xFFu) >= TINYJIT_REGION_MAX_GLOBALS || reg > 0x1FFu : reg >= TINYJIT_MAX_REGS)))
        return false;
    const sljit_s32 dst = lir_phys_reg(jit_lir_inst_defs(lir, inst)[0]);
    sljit_s32 object = 0;
    sljit_sw objectw = 0;
    if(dst < 0 || (pointer && !lir_source(lir, jit_lir_inst_uses(lir, inst)[1], &object, &objectw))) return false;
    const sljit_s32 obj = emit_item_container(c, pointer, object, objectw, reg);
    if(type == tp_tuple)
        sljit_emit_op1(c, SLJIT_MOV_S32, dst, 0, SLJIT_MEM1(obj), (sljit_sw)offsetof(PyObject, slots));
    else
        sljit_emit_op1(c, SLJIT_MOV_S32, dst, 0, SLJIT_MEM1(obj),
                       (sljit_sw)offsetof(PyObject, flex) + (sljit_sw)offsetof(List, length));
    return !out->failed && sljit_get_compiler_error(c) == SLJIT_SUCCESS;
}

/* ITEM_ADDR over (index, items pointer, length): the bounds check and the address. */
static bool emit_region_item_addr_split(TinyJitEmitter* out, const JitLirFunction* lir, const JitLirInst* inst,
                                        int pc) {
    struct sljit_compiler* c = out->compiler;
    if(inst->defs.count != 1 || inst->uses.count != 3) return false;
    const JitLirOperand* uses = jit_lir_inst_uses(lir, inst);
    const sljit_s32 dst = lir_phys_reg(jit_lir_inst_defs(lir, inst)[0]);
    sljit_s32 index, data, length;
    sljit_sw indexw, dataw, lengthw;
    if(dst < 0 || !lir_source(lir, uses[0], &index, &indexw) || !lir_source(lir, uses[1], &data, &dataw) ||
       !lir_source(lir, uses[2], &length, &lengthw))
        return false;
    /* The index and the length in registers dst does not overwrite (R0, R1 otherwise). */
    sljit_s32 idx = index, len = length;
    if(index == SLJIT_IMM || (index & SLJIT_MEM) != 0) { /* dst is written last: it may be the index */
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, index, indexw);
        idx = SLJIT_R0;
    }
    if(length == SLJIT_IMM || (length & SLJIT_MEM) != 0) { /* dst is written last here too */
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, length, lengthw);
        len = SLJIT_R1;
    }
    const py_Type storage = item_storage_type(inst->imm.u32);
    if(inst->imm.u32 & JIT_IMM_ITEM_INDEX_NONNEG) {
        /* The index is known to be >= 0: in range or an IndexError (the
         * interpreter raises it). */
        emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_GREATER_EQUAL, idx, 0, len, 0), pc);
        if(storage)
            sljit_emit_op2_shift(c, SLJIT_ADD | SLJIT_SHL_IMM, dst, 0, data, dataw, idx, 0, storage == tp_bool ? 0 : 3);
        else
            emit_value_index(c, dst, data, dataw, idx, 0);
        return !out->failed && sljit_get_compiler_error(c) == SLJIT_SUCCESS;
    }
    /* 0 <= index < length as one unsigned compare; a negative index (from the
     * end) takes the other path. Out of range either way (IndexError): the
     * interpreter raises it. */
    struct sljit_jump* in_range = sljit_emit_cmp(c, SLJIT_LESS, idx, 0, len, 0);
    emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_SIG_GREATER_EQUAL, idx, 0, SLJIT_IMM, 0), pc);
    sljit_emit_op2(c, SLJIT_ADD, SLJIT_R0, 0, idx, 0, len, 0);
    emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_GREATER_EQUAL, SLJIT_R0, 0, len, 0), pc);
    for(int path = 0; path < 2; path++) {
        const sljit_s32 i = path == 0 ? SLJIT_R0 : idx;
        if(storage)
            sljit_emit_op2_shift(c, SLJIT_ADD | SLJIT_SHL_IMM, dst, 0, data, dataw, i, 0, storage == tp_bool ? 0 : 3);
        else
            emit_value_index(c, dst, data, dataw, i, 0);
        if(path == 1) break;
        struct sljit_jump* done = sljit_emit_jump(c, SLJIT_JUMP);
        struct sljit_label* fast = sljit_emit_label(c);
        if(in_range == NULL || done == NULL || fast == NULL) return false;
        sljit_set_label(in_range, fast);
        in_range = done;
    }
    struct sljit_label* end = sljit_emit_label(c);
    if(end == NULL) return false;
    sljit_set_label(in_range, end);
    return !out->failed && sljit_get_compiler_error(c) == SLJIT_SUCCESS;
}

static bool emit_region_item_addr(TinyJitEmitter* out, const JitLirFunction* lir, const JitLirInst* inst, int pc) {
    struct sljit_compiler* c = out->compiler;
    if(inst->imm.u32 & TINYJIT_ITEM_SPLIT) return emit_region_item_addr_split(out, lir, inst, pc);
    const unsigned reg = inst->aux;
    const py_Type type = (py_Type)(inst->imm.u32 & 0xFFFFu);
    const bool global = (reg & 0x100u) != 0;
    const bool pointer = (inst->imm.u32 & TINYJIT_ITEM_POINTER) != 0;
    if(inst->defs.count != 1 || inst->uses.count != (pointer ? 2u : 1u) || (type != tp_list && type != tp_tuple) ||
       (!pointer && (global ? (reg & 0xFFu) >= TINYJIT_REGION_MAX_GLOBALS || reg > 0x1FFu : reg >= TINYJIT_MAX_REGS)))
        return false;
    const sljit_s32 dst = lir_phys_reg(jit_lir_inst_defs(lir, inst)[0]);
    sljit_s32 index, object = 0;
    sljit_sw indexw, objectw = 0;
    if(dst < 0 || !lir_source(lir, jit_lir_inst_uses(lir, inst)[0], &index, &indexw) ||
       (pointer && !lir_source(lir, jit_lir_inst_uses(lir, inst)[1], &object, &objectw)))
        return false;
    if(!pointer && !(inst->imm.u32 & TINYJIT_ITEM_TYPE_CHECKED)) {
        emit_receiver_load(c, SLJIT_MOV_S16, reg, offsetof(py_TValue, type));
        emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R1, 0, SLJIT_IMM, type), pc);
    }
    /* The builtin __getitem__ was checked at this version (region_item_type). */
    if(!(inst->imm.u32 & TINYJIT_ITEM_VERSION_CHECKED))
        emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_MEM1(SLJIT_S1), RUN_FIELD(type_version),
                                            SLJIT_IMM, (sljit_sw)tinypy_current_vm->type_version), pc);
    /* The index and the container in registers dst does not overwrite (R0, R1
     * otherwise: emitter temporaries the allocator never hands out). */
    sljit_s32 idx = index, obj = SLJIT_R1;
    if(index == SLJIT_IMM || (index & SLJIT_MEM) != 0 || index == dst) {
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, index, indexw);
        idx = SLJIT_R0;
    }
    if(pointer && object != SLJIT_IMM && (object & SLJIT_MEM) == 0 && object != dst) obj = object;
    else if(pointer) sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, object, objectw);
    else emit_receiver_load(c, SLJIT_MOV, reg, offsetof(py_TValue, _obj));
    const sljit_sw ud = (sljit_sw)offsetof(PyObject, flex);
    const py_Type storage = item_storage_type(inst->imm.u32);
    if(type == tp_list) {
        sljit_emit_op1(c,
                       SLJIT_MOV_S16,
                       dst,
                       0,
                       SLJIT_MEM1(obj),
                       ud + (sljit_sw)offsetof(List, item_type));
        emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, dst, 0, SLJIT_IMM, storage), pc);
    }
    if(type == tp_tuple)
        sljit_emit_op1(c, SLJIT_MOV_S32, dst, 0, SLJIT_MEM1(obj), (sljit_sw)offsetof(PyObject, slots));
    else
        sljit_emit_op1(c, SLJIT_MOV_S32, dst, 0, SLJIT_MEM1(obj), ud + (sljit_sw)offsetof(List, length));
    /* 0 <= index < length as one unsigned compare; a negative index (from the
     * end) takes the other path. */
    struct sljit_jump* in_range = sljit_emit_cmp(c, SLJIT_LESS, idx, 0, dst, 0);
    /* Out of range either way (IndexError): the interpreter raises it. */
    emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_SIG_GREATER_EQUAL, idx, 0, SLJIT_IMM, 0), pc);
    sljit_emit_op2(c, SLJIT_ADD, SLJIT_R0, 0, idx, 0, dst, 0);
    emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_GREATER_EQUAL, SLJIT_R0, 0, dst, 0), pc);
    for(int path = 0; path < 2; path++) {
        if(type == tp_tuple)
            sljit_emit_op2(c, SLJIT_ADD, dst, 0, obj, 0, SLJIT_IMM, ud);
        else
            sljit_emit_op1(c, SLJIT_MOV, dst, 0, SLJIT_MEM1(obj), ud + (sljit_sw)offsetof(List, data));
        if(storage)
            sljit_emit_op2_shift(c,
                                 SLJIT_ADD | SLJIT_SHL_IMM,
                                 dst,
                                 0,
                                 dst,
                                 0,
                                 path == 0 ? SLJIT_R0 : idx,
                                 0,
                                 storage == tp_bool ? 0 : 3);
        else
            emit_value_index(c, dst, dst, 0, path == 0 ? SLJIT_R0 : idx, 0);
        if(path == 1) break;
        struct sljit_jump* done = sljit_emit_jump(c, SLJIT_JUMP);
        struct sljit_label* fast = sljit_emit_label(c);
        if(in_range == NULL || done == NULL || fast == NULL) return false;
        sljit_set_label(in_range, fast);
        in_range = done;
    }
    struct sljit_label* end = sljit_emit_label(c);
    if(end == NULL) return false;
    sljit_set_label(in_range, end);
    return !out->failed && sljit_get_compiler_error(c) == SLJIT_SUCCESS;
}

/* DICT_FIND's probes: the entry holding the key, 0 when absent, or -1 when
 * only Python can decide (a user-defined key on the probe's way). */
static sljit_sw SLJIT_FUNC tinyjit_dict_find_int(sljit_sw dict, sljit_sw key) {
    py_TValue k;
    py_newint(&k, (py_i64)key);
    DictEntry* entry;
    if(!tinypy_dict_lookup_primitive((py_Ref)dict, &k, &entry)) return -1;
    return (sljit_sw)(uintptr_t)entry;
}

static sljit_sw SLJIT_FUNC tinyjit_dict_find_value(sljit_sw dict, sljit_sw key) {
    DictEntry* entry;
    if(!tinypy_dict_lookup_primitive((py_Ref)dict, (py_Ref)key, &entry)) return -1;
    return (sljit_sw)(uintptr_t)entry;
}

/* DICT_FIND: the container must be an exact dict (the profile's); see ir.h. */
static bool emit_region_dict_find(TinyJitEmitter* out, const JitLirFunction* lir, const JitLirInst* inst, int pc) {
    struct sljit_compiler* c = out->compiler;
    const unsigned reg = inst->aux;
    const bool global = (reg & 0x100u) != 0, memory_key = (inst->imm.u32 & 0x10000u) != 0;
    const unsigned key_reg = inst->imm.u32 & 0xFFFFu;
    if(inst->defs.count != 1 || inst->uses.count != (memory_key ? 0u : 1u) ||
       (global ? (reg & 0xFFu) >= TINYJIT_REGION_MAX_GLOBALS || reg > 0x1FFu : reg >= TINYJIT_MAX_REGS) ||
       (memory_key && key_reg >= TINYJIT_MAX_REGS))
        return false;
    const sljit_s32 dst = lir_phys_reg(jit_lir_inst_defs(lir, inst)[0]);
    sljit_s32 key = SLJIT_IMM;
    sljit_sw keyw = 0;
    if(dst < 0 || (!memory_key && !lir_source(lir, jit_lir_inst_uses(lir, inst)[0], &key, &keyw))) return false;
    if(global) {
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S1),
                       RUN_FIELD(global_slots) + (sljit_sw)((reg & 0xFFu) * sizeof(NameDict_KV*)));
        sljit_emit_op2(c, SLJIT_ADD, SLJIT_R0, 0, SLJIT_R0, 0, SLJIT_IMM, (sljit_sw)offsetof(NameDict_KV, value));
    } else {
        sljit_emit_op2(c, SLJIT_ADD, SLJIT_R0, 0, SLJIT_S0, 0, SLJIT_IMM, field_offset(reg, 0));
    }
    sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0), (sljit_sw)offsetof(py_TValue, type));
    emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R1, 0, SLJIT_IMM, tp_dict), pc);
    if(memory_key) sljit_emit_op2(c, SLJIT_ADD, SLJIT_R1, 0, SLJIT_S0, 0, SLJIT_IMM, field_offset(key_reg, 0));
    else sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, key, keyw);
    sljit_emit_icall(c, SLJIT_CALL, SLJIT_ARGS2(W, W, W), SLJIT_IMM,
                     memory_key ? SLJIT_FUNC_ADDR(tinyjit_dict_find_value) : SLJIT_FUNC_ADDR(tinyjit_dict_find_int));
    emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, -1), pc);
    sljit_emit_op1(c, SLJIT_MOV, dst, 0, SLJIT_R0, 0);
    return !out->failed && sljit_get_compiler_error(c) == SLJIT_SUCCESS;
}

/* ITEM_STORE (see ir.h): a number written as a whole value, or a value
 * copied from a register. Only a heap reference can create an old-to-young
 * edge: one stored into a list that is old and not yet remembered
 * (TINYPY_GC_UNLOGGED) leaves first, and the interpreter's store logs the
 * list, so later ones stay here until the next collection. */
static bool emit_region_item_store(TinyJitEmitter* out, const JitLirFunction* lir, const JitLirInst* inst, int pc) {
    struct sljit_compiler* c = out->compiler;
    const unsigned list_reg = inst->aux & 0xFFFFu, value_reg = inst->aux >> 16;
    const bool copy = (inst->imm.u32 & 0x100u) != 0;
    const unsigned kind = inst->imm.u32 & 0xFFu;
    const py_Type storage = item_storage_type(inst->imm.u32);
    const bool global = (list_reg & 0x100u) != 0;
    if(inst->defs.count != 0 || inst->uses.count != (copy ? 1u : 2u) ||
       (global ? (list_reg & 0xFFu) >= TINYJIT_REGION_MAX_GLOBALS || list_reg > 0x1FFu
               : list_reg >= TINYJIT_MAX_REGS) ||
       (copy && value_reg >= TINYJIT_MAX_REGS) || (!copy && kind > 2u))
        return false;
    sljit_s32 addr;
    sljit_sw addrw;
    if(!lir_source(lir, jit_lir_inst_uses(lir, inst)[0], &addr, &addrw)) return false;
    if(storage) {
        sljit_s32 src;
        sljit_sw srcw;
        sljit_s32 base = SLJIT_R1;
        if(lir_is_gpr(addr)) base = addr; /* no copy of an address already in a register */
        else sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, addr, addrw);
        if(copy) {
            sljit_emit_op1(c,
                           SLJIT_MOV_S16,
                           SLJIT_R0,
                           0,
                           SLJIT_MEM1(SLJIT_S0),
                           field_offset(value_reg, offsetof(py_TValue, type)));
            emit_guard_exit(out,
                            sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, storage),
                            pc);
            sljit_emit_op1(c,
                           SLJIT_MOV_U8,
                           SLJIT_R0,
                           0,
                           SLJIT_MEM1(SLJIT_S0),
                           field_offset(value_reg, offsetof(py_TValue, is_ptr)));
            emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, 0), pc);
            src = SLJIT_MEM1(SLJIT_S0);
            srcw = field_offset(value_reg, offsetof(py_TValue, _i64));
        } else {
            py_Type actual = kind == 0 ? tp_int : kind == 1 ? tp_bool : tp_float;
            if(actual != storage) {
                emit_guard_exit(out, sljit_emit_jump(c, SLJIT_JUMP), pc);
                return !out->failed;
            }
            if(!lir_source(lir, jit_lir_inst_uses(lir, inst)[1], &src, &srcw)) return false;
        }
        if(storage == tp_float)
            sljit_emit_fop1(c, SLJIT_MOV_F64, SLJIT_MEM1(base), 0, src, srcw);
        else
            sljit_emit_op1(c,
                           storage == tp_bool ? SLJIT_MOV_U8 : SLJIT_MOV,
                           SLJIT_MEM1(base),
                           0,
                           src,
                           srcw);
        return !out->failed && sljit_get_compiler_error(c) == SLJIT_SUCCESS;
    }
    if(!copy) {
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, addr, addrw);
        if(!emit_value_write(out, lir, jit_lir_inst_uses(lir, inst)[1], SLJIT_R1, 0, kind))
            return false;
        return !out->failed && sljit_get_compiler_error(c) == SLJIT_SUCCESS;
    }
    sljit_emit_op1(c, SLJIT_MOV_U8, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0), field_offset(value_reg, offsetof(py_TValue, is_ptr)));
    struct sljit_jump* scalar = sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, 0);
    emit_receiver_load(c, SLJIT_MOV, list_reg, offsetof(py_TValue, _obj)); /* R1 = the list */
    sljit_emit_op1(c, SLJIT_MOV_U8, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_R1), (sljit_sw)offsetof(PyObject, gc_marked));
    emit_guard_exit(out, sljit_emit_bit_jump(c, SLJIT_NOT_ZERO | SLJIT_32, SLJIT_R0, 0,
                                             __builtin_ctz((unsigned)TINYPY_GC_UNLOGGED)), pc);
    struct sljit_label* store = sljit_emit_label(c);
    if(scalar == NULL || store == NULL) return false;
    sljit_set_label(scalar, store);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, addr, addrw);
    for(size_t i = 0; i < sizeof(py_TValue); i += sizeof(uint64_t)) {
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0), field_offset(value_reg, i));
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_MEM1(SLJIT_R1), (sljit_sw)i, SLJIT_R0, 0);
    }
    return !out->failed && sljit_get_compiler_error(c) == SLJIT_SUCCESS;
}

/* TRUTH (see ir.h): a type dispatch to the inline tests, else an exit. */
static bool emit_region_truth(TinyJitEmitter* out, const JitLirFunction* lir, const JitLirInst* inst, int pc) {
    struct sljit_compiler* c = out->compiler;
    const unsigned reg = inst->aux;
    if(inst->defs.count != 1 || inst->uses.count != 0 || reg >= TINYJIT_MAX_REGS) return false;
    const JitLirOperand def = jit_lir_inst_defs(lir, inst)[0];
    const sljit_s32 dst = lir_phys_reg(def);
    if(dst < 0 || preg_is_fpr(def.as.preg)) return false;
    const sljit_sw at = field_offset(reg, 0);
    const sljit_sw payload = at + (sljit_sw)offsetof(py_TValue, _i64);
    const sljit_sw ud = (sljit_sw)offsetof(PyObject, flex);
    struct sljit_jump* done[16];
    int ndone = 0;
    struct sljit_jump* to[8];
    int nto = 0;
    sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0), at + (sljit_sw)offsetof(py_TValue, type));
    /* bool / int: the payload word is not zero (a bool's 0 or 1 fills it). */
    struct sljit_jump* is_bool = sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, tp_bool);
    struct sljit_jump* is_int = sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, tp_int);
    struct sljit_jump* is_none = sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, tp_NoneType);
    struct sljit_jump* is_float = sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, tp_float);
    for(int i = 0; i < 4; i++) {
        const py_Type type = (py_Type)((inst->imm.u64 >> (16 * i)) & 0xFFFFu);
        if(type != 0) to[nto++] = sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, type);
    }
    const int always_end = nto;
    struct sljit_jump* is_list = sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, tp_list);
    struct sljit_jump* is_tuple = sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, tp_tuple);
    struct sljit_jump* is_dict = sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, tp_dict);
    struct sljit_jump* is_str = sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, tp_str);
    /* Another type: the interpreter decides (it may call Python code). */
    emit_guard_exit(out, sljit_emit_jump(c, SLJIT_JUMP), pc);
    /* bool / int */
    struct sljit_label* word = sljit_emit_label(c);
    sljit_set_label(is_bool, word);
    sljit_set_label(is_int, word);
    sljit_emit_op2u(c, SLJIT_SUB | SLJIT_SET_Z, SLJIT_MEM1(SLJIT_S0), payload, SLJIT_IMM, 0);
    sljit_emit_op_flags(c, SLJIT_MOV, dst, 0, SLJIT_NOT_ZERO);
    done[ndone++] = sljit_emit_jump(c, SLJIT_JUMP);
    /* None */
    sljit_set_label(is_none, sljit_emit_label(c));
    sljit_emit_op1(c, SLJIT_MOV, dst, 0, SLJIT_IMM, 0);
    done[ndone++] = sljit_emit_jump(c, SLJIT_JUMP);
    /* float: not equal to 0.0, NaN included */
    sljit_set_label(is_float, sljit_emit_label(c));
    sljit_emit_fop1(c, SLJIT_MOV_F64, SLJIT_FR0, 0, SLJIT_MEM1(SLJIT_S0), at + (sljit_sw)offsetof(py_TValue, _f64));
    sljit_emit_fset64(c, SLJIT_FR1, 0.0);
    sljit_emit_fop1(c, SLJIT_CMP_F64 | SLJIT_SET(SLJIT_UNORDERED_OR_NOT_EQUAL & 0xfe), SLJIT_FR0, 0, SLJIT_FR1, 0);
    sljit_emit_op_flags(c, SLJIT_MOV, dst, 0, SLJIT_UNORDERED_OR_NOT_EQUAL);
    done[ndone++] = sljit_emit_jump(c, SLJIT_JUMP);
    /* Instances always true */
    if(always_end > 0) {
        struct sljit_label* yes = sljit_emit_label(c);
        for(int i = 0; i < always_end; i++) sljit_set_label(to[i], yes);
        sljit_emit_op1(c, SLJIT_MOV, dst, 0, SLJIT_IMM, 1);
        done[ndone++] = sljit_emit_jump(c, SLJIT_JUMP);
    }
    /* Sized builtins: their length (a 32-bit int) is not zero. */
    struct sljit_jump* const sized[3] = {is_list, is_tuple, is_dict};
    const sljit_sw length_at[3] = {ud + (sljit_sw)offsetof(List, length), (sljit_sw)offsetof(PyObject, slots),
                                   ud + (sljit_sw)offsetof(Dict, length)};
    for(int k = 0; k < 3; k++) {
        if(sized[k] == NULL) continue;
        sljit_set_label(sized[k], sljit_emit_label(c));
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_S0), at + (sljit_sw)offsetof(py_TValue, _obj));
        sljit_emit_op2u(c, SLJIT_SUB32 | SLJIT_SET_Z, SLJIT_MEM1(SLJIT_R1), length_at[k], SLJIT_IMM, 0);
        sljit_emit_op_flags(c, SLJIT_MOV, dst, 0, SLJIT_NOT_ZERO);
        done[ndone++] = sljit_emit_jump(c, SLJIT_JUMP);
    }
    /* str: its byte size, kept in `extra` for an inline string, else first in
     * the object's c11_string. */
    sljit_set_label(is_str, sljit_emit_label(c));
    sljit_emit_op1(c, SLJIT_MOV_U8, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_S0), at + (sljit_sw)offsetof(py_TValue, is_ptr));
    struct sljit_jump* heap = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R1, 0, SLJIT_IMM, 0);
    sljit_emit_op2u(c, SLJIT_SUB32 | SLJIT_SET_Z, SLJIT_MEM1(SLJIT_S0), at + (sljit_sw)offsetof(py_TValue, extra), SLJIT_IMM, 0);
    sljit_emit_op_flags(c, SLJIT_MOV, dst, 0, SLJIT_NOT_ZERO);
    done[ndone++] = sljit_emit_jump(c, SLJIT_JUMP);
    sljit_set_label(heap, sljit_emit_label(c));
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_S0), at + (sljit_sw)offsetof(py_TValue, _obj));
    sljit_emit_op2u(c, SLJIT_SUB32 | SLJIT_SET_Z, SLJIT_MEM1(SLJIT_R1),
                    ud + TINYPY_HEAP_STR_PREFIX + (sljit_sw)offsetof(c11_string, size), SLJIT_IMM, 0);
    sljit_emit_op_flags(c, SLJIT_MOV, dst, 0, SLJIT_NOT_ZERO);
    done[ndone++] = sljit_emit_jump(c, SLJIT_JUMP);
    struct sljit_label* end = sljit_emit_label(c);
    for(int i = 0; i < ndone; i++) sljit_set_label(done[i], end);
    return !out->failed && sljit_get_compiler_error(c) == SLJIT_SUCCESS;
}

/* ITEM_LOAD: the item at the address operand, as a number or copied into a register. */
static bool emit_region_item_load(TinyJitEmitter* out, const JitLirFunction* lir, const JitLirInst* inst, int pc) {
    struct sljit_compiler* c = out->compiler;
    const uint32_t expected = inst->imm.u32 & 0xFFFFu;
    const bool entry = (inst->imm.u32 & TINYJIT_ITEM_ENTRY) != 0;
    sljit_s32 addr;
    sljit_sw addrw;
    sljit_s32 base = SLJIT_R1; /* the item's address */
    if((inst->uses.count != 1 && inst->uses.count != 2) ||
       !lir_source(lir, jit_lir_inst_uses(lir, inst)[0], &addr, &addrw))
        return false;
    if(inst->uses.count == 2) {
        /* (items, index): a list/tuple iterator's item, its index in range. */
        sljit_s32 index;
        sljit_sw indexw;
        if(!lir_source(lir, jit_lir_inst_uses(lir, inst)[1], &index, &indexw)) return false;
        const py_Type storage = item_storage_type(inst->imm.u32);
        if(storage == tp_bool)
            sljit_emit_op2(c, SLJIT_ADD, SLJIT_R1, 0, addr, addrw, index, indexw);
        else if(storage)
            sljit_emit_op2_shift(c,
                                 SLJIT_ADD | SLJIT_SHL_IMM,
                                 SLJIT_R1,
                                 0,
                                 addr,
                                 addrw,
                                 index,
                                 indexw,
                                 3);
        else
            emit_value_index(c, SLJIT_R1, addr, addrw, index, indexw);
    } else if(entry || !lir_is_gpr(addr)) {
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, addr, addrw);
    } else {
        base = addr; /* the address is already in a register: no copy */
    }
    if(entry) {
        /* A dict entry: absent (KeyError or __missing__) resumes the interpreter. */
        emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R1, 0, SLJIT_IMM, 0), pc);
        sljit_emit_op2(c, SLJIT_ADD, SLJIT_R1, 0, SLJIT_R1, 0, SLJIT_IMM, (sljit_sw)offsetof(DictEntry, val));
    }
    const py_Type storage = item_storage_type(inst->imm.u32);
    if(storage) {
        if(expected == 0) {
            if(inst->defs.count != 0 || inst->aux >= TINYJIT_MAX_REGS) return false;
            sljit_emit_op1(c,
                           storage == tp_bool ? SLJIT_MOV_U8 : SLJIT_MOV,
                           SLJIT_R0,
                           0,
                           SLJIT_MEM1(base),
                           0);
            sljit_emit_op1(c,
                           SLJIT_MOV,
                           SLJIT_MEM1(SLJIT_S0),
                           field_offset(inst->aux, 0),
                           SLJIT_IMM,
                           scalar_header_word(storage));
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
            if(storage == tp_bool)
                sljit_emit_op2(c, SLJIT_SHL, SLJIT_R0, 0, SLJIT_R0, 0, SLJIT_IMM, 56);
#endif
            sljit_emit_op1(c,
                           SLJIT_MOV,
                           SLJIT_MEM1(SLJIT_S0),
                           field_offset(inst->aux, offsetof(py_TValue, _i64)),
                           SLJIT_R0,
                           0);
        } else {
            if(inst->defs.count != 1) return false;
            const sljit_s32 dst = lir_phys_reg(jit_lir_inst_defs(lir, inst)[0]);
            if(dst < 0) return false;
            if(expected == tp_float && storage == tp_int)
                sljit_emit_fop1(c, SLJIT_CONV_F64_FROM_SW, dst, 0, SLJIT_MEM1(base), 0);
            else if(expected != (uint32_t)storage)
                emit_guard_exit(out, sljit_emit_jump(c, SLJIT_JUMP), pc);
            else if(storage == tp_float)
                sljit_emit_fop1(c, SLJIT_MOV_F64, dst, 0, SLJIT_MEM1(base), 0);
            else
                sljit_emit_op1(c,
                               storage == tp_bool ? SLJIT_MOV_U8 : SLJIT_MOV,
                               dst,
                               0,
                               SLJIT_MEM1(base),
                               0);
        }
        return !out->failed && sljit_get_compiler_error(c) == SLJIT_SUCCESS;
    }
    if(expected == 0) {
        if(inst->defs.count != 0 || inst->aux >= TINYJIT_MAX_REGS) return false;
        for(size_t i = 0; i < sizeof(py_TValue); i += sizeof(uint64_t)) {
            sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(base), (sljit_sw)i);
            sljit_emit_op1(c, SLJIT_MOV, SLJIT_MEM1(SLJIT_S0), field_offset(inst->aux, i), SLJIT_R0, 0);
        }
        return sljit_get_compiler_error(c) == SLJIT_SUCCESS;
    }
    if(inst->defs.count != 1 ||
       (expected != (uint32_t)tp_int && expected != (uint32_t)tp_float && expected != (uint32_t)tp_bool))
        return false;
    const JitLirOperand def = jit_lir_inst_defs(lir, inst)[0];
    const sljit_s32 dst = lir_phys_reg(def);
    if(dst < 0) return false;
    sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R0, 0, SLJIT_MEM1(base), (sljit_sw)offsetof(py_TValue, type));
    if(expected == (uint32_t)tp_bool) {
        /* A bool item: 0 or 1 from its byte (the rest of the payload is not written). */
        if(preg_is_fpr(def.as.preg)) return false;
        emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, tp_bool), pc);
        sljit_emit_op1(c, SLJIT_MOV_U8, dst, 0, SLJIT_MEM1(base), (sljit_sw)offsetof(py_TValue, _bool));
        return !out->failed && sljit_get_compiler_error(c) == SLJIT_SUCCESS;
    }
    if(expected == (uint32_t)tp_int) {
        emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, tp_int), pc);
        sljit_emit_op1(c, SLJIT_MOV, dst, 0, SLJIT_MEM1(base), (sljit_sw)offsetof(py_TValue, _i64));
        return !out->failed && sljit_get_compiler_error(c) == SLJIT_SUCCESS;
    }
    if(!preg_is_fpr(def.as.preg)) return false;
    /* A float, or an int the float operation converts. */
    struct sljit_jump* is_float = sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, tp_float);
    emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, tp_int), pc);
    sljit_emit_fop1(c, SLJIT_CONV_F64_FROM_SW, dst, 0, SLJIT_MEM1(base), (sljit_sw)offsetof(py_TValue, _i64));
    struct sljit_jump* done = sljit_emit_jump(c, SLJIT_JUMP);
    struct sljit_label* float_label = sljit_emit_label(c);
    sljit_emit_fop1(c, SLJIT_MOV_F64, dst, 0, SLJIT_MEM1(base), (sljit_sw)offsetof(py_TValue, _f64));
    struct sljit_label* done_label = sljit_emit_label(c);
    if(is_float == NULL || done == NULL || float_label == NULL || done_label == NULL) return false;
    sljit_set_label(is_float, float_label);
    sljit_set_label(done, done_label);
    return !out->failed && sljit_get_compiler_error(c) == SLJIT_SUCCESS;
}

/* DICT_NEXT: from the entry operand on, the first whose key is not nil (a
 * deleted entry) before the end operand, or the end. Only R0/R1 are used. */
static bool emit_region_dict_next(TinyJitEmitter* out, const JitLirFunction* lir, const JitLirInst* inst) {
    struct sljit_compiler* c = out->compiler;
    if(inst->defs.count != 1 || inst->uses.count != 2) return false;
    const sljit_s32 dst = lir_phys_reg(jit_lir_inst_defs(lir, inst)[0]);
    const JitLirOperand* uses = jit_lir_inst_uses(lir, inst);
    sljit_s32 cur, end;
    sljit_sw curw, endw;
    if(dst < 0 || !lir_source(lir, uses[0], &cur, &curw) || !lir_source(lir, uses[1], &end, &endw)) return false;
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, cur, curw);
    struct sljit_label* loop = sljit_emit_label(c);
    struct sljit_jump* at_end = sljit_emit_cmp(c, SLJIT_GREATER_EQUAL, SLJIT_R0, 0, end, endw);
    sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0),
                   (sljit_sw)(offsetof(DictEntry, key) + offsetof(py_TValue, type)));
    struct sljit_jump* live = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R1, 0, SLJIT_IMM, tp_nil);
    sljit_emit_op2(c, SLJIT_ADD, SLJIT_R0, 0, SLJIT_R0, 0, SLJIT_IMM, (sljit_sw)sizeof(DictEntry));
    struct sljit_jump* again = sljit_emit_jump(c, SLJIT_JUMP);
    struct sljit_label* done = sljit_emit_label(c);
    if(loop == NULL || at_end == NULL || live == NULL || again == NULL || done == NULL) return false;
    sljit_set_label(again, loop);
    sljit_set_label(at_end, done);
    sljit_set_label(live, done);
    sljit_emit_op1(c, SLJIT_MOV, dst, 0, SLJIT_R0, 0);
    return sljit_get_compiler_error(c) == SLJIT_SUCCESS;
}

/* SELECT: dst = cond ? a : b, through R0/FR0 (dst may share a register with either arm). */
static bool emit_region_select(TinyJitEmitter* out, const JitLirFunction* lir, const JitLirInst* inst) {
    struct sljit_compiler* c = out->compiler;
    if(inst->defs.count != 1 || inst->uses.count != 3) return false;
    const JitLirOperand def = jit_lir_inst_defs(lir, inst)[0];
    const JitLirOperand* uses = jit_lir_inst_uses(lir, inst);
    const sljit_s32 dst = lir_phys_reg(def);
    sljit_s32 cond, yes, no;
    sljit_sw condw, yesw, now;
    if(dst < 0 || !lir_source(lir, uses[0], &cond, &condw) || !lir_source(lir, uses[1], &yes, &yesw) ||
       !lir_source(lir, uses[2], &no, &now))
        return false;
    const bool fpr = preg_is_fpr(def.as.preg);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, cond, condw);
    if(fpr) {
        if(yes == SLJIT_IMM || no == SLJIT_IMM) return false;
        sljit_emit_fop1(c, SLJIT_MOV_F64, SLJIT_FR0, 0, no, now);
    } else {
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, no, now);
    }
    struct sljit_jump* keep = sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R1, 0, SLJIT_IMM, 0);
    if(fpr) sljit_emit_fop1(c, SLJIT_MOV_F64, SLJIT_FR0, 0, yes, yesw);
    else sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, yes, yesw);
    struct sljit_label* chosen = sljit_emit_label(c);
    if(keep == NULL || chosen == NULL) return false;
    sljit_set_label(keep, chosen);
    if(fpr) sljit_emit_fop1(c, SLJIT_MOV_F64, dst, 0, SLJIT_FR0, 0);
    else sljit_emit_op1(c, SLJIT_MOV, dst, 0, SLJIT_R0, 0);
    return sljit_get_compiler_error(c) == SLJIT_SUCCESS;
}

/* The current of the range iterator in register `reg` (or the index of a
 * list/tuple iterator, RANGE_ITER_*) becomes `value`. */
static bool emit_range_current_write(TinyJitEmitter* out, const JitLirFunction* lir, JitLirOperand value,
                                     unsigned reg, uint32_t kind, sljit_s32 step, sljit_sw stepw) {
    struct sljit_compiler* c = out->compiler;
    sljit_s32 src;
    sljit_sw srcw;
    if(reg >= TINYJIT_MAX_REGS || kind > RANGE_ITER_ITEMS || !lir_source(lir, value, &src, &srcw)) return false;
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0), field_offset(reg, offsetof(py_TValue, _obj)));
    if(kind == RANGE_ITER_RANGE) {
        if(step != 0) { /* TINYJIT_EXIT_RANGE_ADVANCE: current + step (never overflows: the body computed it) */
            sljit_emit_op2(c, SLJIT_ADD, SLJIT_R1, 0, src, srcw, step, stepw);
            src = SLJIT_R1;
            srcw = 0;
        }
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_MEM1(SLJIT_R0), range_field_offset(0), src, srcw);
    } else if(kind == RANGE_ITER_DICT || kind == RANGE_ITER_ITEMS) {
        /* The dict iterator's entry pointer. */
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_MEM1(SLJIT_R0), TINYJIT_SEQ_ITER_UD + (sljit_sw)offsetof(DictIterator, curr),
                       src, srcw);
    } else {
        const sljit_sw index = TINYJIT_SEQ_ITER_UD + (sljit_sw)(kind == RANGE_ITER_LIST ? offsetof(list_iterator, index)
                                                                                       : offsetof(tuple_iterator, index));
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, src, srcw);
        sljit_emit_op1(c, SLJIT_MOV32, SLJIT_MEM1(SLJIT_R0), index, SLJIT_R1, 0);
    }
    return sljit_get_compiler_error(c) == SLJIT_SUCCESS;
}

/* Exit stubs run with the guard's register assignment still intact. */
static bool emit_exit_stubs(TinyJitEmitter* out) {
    struct sljit_compiler* c = out->compiler;
    for(uint32_t i = 0; i < out->stub_count; i++) {
        const TinyExitStub* stub = &out->stubs[i];
        const JitLirFunction* lir = &stub->island->lir;
        if(stub->state >= (JitLirStateId)lir->states.length) return false;
        const JitLirState* state = c11__at(JitLirState, &lir->states, stub->state);
        const JitLirOperand* values = jit_lir_state_locals(lir, state);
        const uint32_t* regs = stub->island->exit_regs + stub->island->exit_offset[stub->state];
        if(!jump_list_bind((TinyJumpList*)&stub->jumps, sljit_emit_label(c))) return false;
        if(stub->restore.op != 0) /* the operand the result overwrote */
            sljit_emit_op2(c, stub->restore.op, stub->restore.reg, 0, stub->restore.reg, 0, stub->restore.src,
                           stub->restore.srcw);
        sljit_s32 flag = SLJIT_IMM, step = 0;
        sljit_sw flagw = 1, stepw = 0;
        for(uint32_t k = 0; k < state->locals.count; k++) {
            const unsigned kind = (regs[k] >> 8) & 7u;
            const bool global = (regs[k] & TINYJIT_EXIT_GLOBAL) != 0;
            if(regs[k] & TINYJIT_EXIT_ARG) {
                /* A field of a virtual object, before any build calls out. */
                sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S1), RUN_FIELD(scratch));
                if(!emit_value_write(out, lir, values[k], SLJIT_R0, (sljit_sw)((regs[k] & 0xFFu) * sizeof(py_TValue)), kind))
                    return false;
            } else if(regs[k] & TINYJIT_EXIT_BUILD) {
                const int plan = region_code_vplan(out, stub->island, (regs[k] >> 16) & 0xFFu);
                if(plan < 0) return false;
                emit_region_build_call(c, plan, regs[k] >> 24, regs[k] & 0xFFu, global, kind == 1u);
            } else if(regs[k] & TINYJIT_EXIT_COPY) {
                emit_region_copy(c, regs[k] & 0xFFu, global, (regs[k] >> 16) & 0xFFu,
                                 (regs[k] & TINYJIT_EXIT_COPY_GLOBAL) != 0);
            } else if(regs[k] & TINYJIT_EXIT_RANGE) {
                /* A range loop iterated in registers: the iterator goes on from here. */
                if(regs[k] & TINYJIT_EXIT_RANGE_STEP) {
                    if(!lir_source(lir, values[k], &step, &stepw)) return false;
                    continue;
                }
                const bool advance = (regs[k] & TINYJIT_EXIT_RANGE_ADVANCE) != 0;
                if(advance && step == 0) return false;
                if(!emit_range_current_write(out, lir, values[k], regs[k] & 0xFFu, (regs[k] >> 17) & 7u,
                                             advance ? step : 0, advance ? stepw : 0))
                    return false;
                step = 0;
            } else if(regs[k] & TINYJIT_EXIT_FLAG) {
                if(!lir_source(lir, values[k], &flag, &flagw)) return false;
            } else if(regs[k] & TINYJIT_EXIT_IF_ITERATED) {
                /* A lazily carried local: real only once the loop iterated. */
                if(flag == SLJIT_IMM && flagw == 0) continue;
                struct sljit_jump* skip = flag == SLJIT_IMM ? NULL : sljit_emit_cmp(c, SLJIT_EQUAL, flag, flagw, SLJIT_IMM, 0);
                if(!emit_deferred_write(out, lir, values[k], regs[k] & 0xFFu, kind)) return false;
                if(skip != NULL) {
                    struct sljit_label* done = sljit_emit_label(c);
                    if(done == NULL) return false;
                    sljit_set_label(skip, done);
                }
            } else if(global) {
                /* A region global's pending value goes back to its slot. */
                if((regs[k] & 0xFFu) >= TINYJIT_REGION_MAX_GLOBALS) return false;
                emit_global_slot_address(c, regs[k] & 0xFFu);
                if(!emit_value_write(out, lir, values[k], SLJIT_R0, (sljit_sw)offsetof(NameDict_KV, value), kind))
                    return false;
            } else if(!emit_deferred_write(out, lir, values[k], regs[k] & 0xFFu, kind)) {
                return false;
            }
        }
        remember(out, sljit_emit_jump(c, SLJIT_JUMP), stub->pc, true);
    }
    return sljit_get_compiler_error(c) == SLJIT_SUCCESS && !out->failed;
}

static void emit_branch(TinyJitEmitter* out, int from, int target);
static bool emit_lir_effect(TinyJitEmitter* out, int pc);
static void emit_truthy_input(TinyJitEmitter* out, unsigned reg, int pc);

static bool emit_mir_inline_guard(TinyJitEmitter* out, const TinyJitIsland* island, int pc) {
    if(island->inline_decls == NULL) return false;
    FuncDecl* decl = island->inline_decls[pc - island->first_pc];
    if(decl == NULL || decl->regcode == NULL || out->target == NULL) return false;
    TinyJitCode* target = (TinyJitCode*)out->target;
    struct sljit_compiler* c = out->compiler;
    if(target->inlined_count >= TINYJIT_MAX_INLINED) {
        emit_guard_exit(out, sljit_emit_jump(c, SLJIT_JUMP), pc);
        return !out->failed;
    }
    const RegBytecode call = c11__getitem(RegBytecode, &out->code->code, pc);
    const unsigned a = RBC_A(call);
    const sljit_sw fn = (sljit_sw)offsetof(PyObject, flex);
    sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0),
                   field_offset(a, offsetof(py_TValue, type)));
    emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, tp_function), pc);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0),
                   field_offset(a, offsetof(py_TValue, _obj)));
    emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_MEM1(SLJIT_R0),
                                       fn + (sljit_sw)offsetof(Function, decl),
                                       SLJIT_IMM, (sljit_sw)(uintptr_t)decl), pc);
    emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_MEM1(SLJIT_R0),
                                       fn + (sljit_sw)offsetof(Function, cfunc), SLJIT_IMM, 0), pc);
    sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0),
                   field_offset(a + 1, offsetof(py_TValue, type)));
    emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, tp_nil), pc);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S1), RUN_FIELD(vm));
    emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_MEM1(SLJIT_R0),
                                       offsetof(VM, trace_info.func), SLJIT_IMM, 0), pc);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0), offsetof(VM, heap.gc_counter));
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R2, 0, SLJIT_MEM1(SLJIT_R0), offsetof(VM, heap.gc_threshold));
    emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_GREATER_EQUAL, SLJIT_R1, 0, SLJIT_R2, 0), pc);
    sljit_emit_op1(c, SLJIT_MOV_S32, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0), offsetof(VM, recursion_depth));
    sljit_emit_op2(c, SLJIT_ADD, SLJIT_R1, 0, SLJIT_R1, 0, SLJIT_IMM, 1);
    sljit_emit_op1(c, SLJIT_MOV_S32, SLJIT_R2, 0, SLJIT_MEM1(SLJIT_R0), offsetof(VM, max_recursion_depth));
    emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_SIG_GREATER_EQUAL, SLJIT_R1, 0, SLJIT_R2, 0), pc);
    sljit_emit_op2(c, SLJIT_ADD, SLJIT_R1, 0, SLJIT_S0, 0, SLJIT_IMM,
                   (out->code->nregs + 2 + decl->regcode->nregs +
                    TINYJIT_INLINE_OBJECTS * TINYJIT_INLINE_OBJECT_SLOTS) *
                       sizeof(py_TValue));
    emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_GREATER, SLJIT_R1, 0,
                                       SLJIT_MEM1(SLJIT_R0), offsetof(VM, stack.end)), pc);
#if TINYPY_ENABLE_WATCHDOG
    emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_MEM1(SLJIT_R0),
                                       offsetof(VM, watchdog_info.max_reset_time), SLJIT_IMM, 0), pc);
#endif
    TINYPY_INCREF(decl);
    target->inlined[target->inlined_count++] = decl;
    return !out->failed && sljit_get_compiler_error(c) == SLJIT_SUCCESS;
}


/* LIR block `b` of an island or region; jumps to other blocks are queued. */
/* Where a jump to block `b` ends up: through blocks that only jump on. */
static uint32_t lir_jump_target(const JitLirFunction* lir, uint32_t b) {
    for(int depth = 0; depth < 8 && b != 0 && b < (uint32_t)lir->blocks.length; depth++) {
        const JitLirBlock* block = c11__at(JitLirBlock, &lir->blocks, b);
        const JitLirInst* jump = NULL;
        bool only = true;
        c11__foreach(JitLirInst, &block->insts, inst) {
            if(inst->removed || inst->op == JIT_LIR_NOP) continue;
            if(jump != NULL || inst->op != JIT_LIR_JUMP) {
                only = false;
                break;
            }
            jump = inst;
        }
        if(!only || jump == NULL || jump->target == b) break;
        b = jump->target;
    }
    return b;
}

/* The instruction after / before `inst` in its block, skipping what emits nothing. */
static const JitLirInst* lir_next_inst(const JitLirBlock* block, const JitLirInst* inst) {
    const JitLirInst* end = (const JitLirInst*)block->insts.data + block->insts.length;
    for(const JitLirInst* next = inst + 1; next < end; next++)
        if(!next->removed && next->op != JIT_LIR_NOP && next->op != JIT_LIR_SAFEPOINT) return next;
    return NULL;
}

static const JitLirInst* lir_prev_inst(const JitLirBlock* block, const JitLirInst* inst) {
    const JitLirInst* begin = (const JitLirInst*)block->insts.data;
    for(const JitLirInst* prev = inst; prev > begin;) {
        prev--;
        if(!prev->removed && prev->op != JIT_LIR_NOP && prev->op != JIT_LIR_SAFEPOINT) return prev;
    }
    return NULL;
}

/* The branch a fused compare jumps with (right after it), or NULL. */
static const JitLirInst* lir_fused_branch(const JitLirFunction* lir, const JitLirBlock* block, const JitLirInst* cmp) {
    if((cmp->flags & TINYJIT_LIR_FUSED_COMPARE) == 0u || cmp->defs.count != 1) return NULL;
    const JitLirInst* end = (const JitLirInst*)block->insts.data + block->insts.length;
    for(const JitLirInst* next = cmp + 1; next < end; next++) {
        if(next->removed || next->op == JIT_LIR_NOP) continue;
        if(next->op != JIT_LIR_BRANCH || next->uses.count != 1 ||
           next->source.bytecode_ip != cmp->source.bytecode_ip ||
           !lir_same_operand(jit_lir_inst_uses(lir, next)[0], jit_lir_inst_defs(lir, cmp)[0]))
            return NULL;
        return next;
    }
    return NULL;
}

/* A FOLDED producer and its consumer, still adjacent after register
 * allocation with the value passing straight between them: the consumer
 * reads the producer's operand instead (nothing in between writes it), and
 * the producer emits nothing. Both sides ask this, so they agree. */
static bool lir_fold_pair(const JitLirFunction* lir, const JitLirBlock* block, const JitLirInst* producer,
                          const JitLirInst* consumer) {
    if(producer == NULL || consumer == NULL || (producer->flags & TINYJIT_LIR_FOLDED) == 0u ||
       lir_next_inst(block, producer) != consumer || producer->defs.count != 1 || producer->uses.count != 2 ||
       consumer->uses.count != 2 ||
       !lir_same_operand(jit_lir_inst_defs(lir, producer)[0], jit_lir_inst_uses(lir, consumer)[0]))
        return false;
    if((consumer->flags & TINYJIT_LIR_EXTRACT) != 0u)
        return consumer->op == JIT_LIR_AND_I64 && producer->op == JIT_LIR_SHR_I64;
    if((consumer->flags & TINYJIT_LIR_MASK_TEST) != 0u)
        return consumer->op == JIT_LIR_CMP_I64 && lir_fused_branch(lir, block, consumer) != NULL;
    return false;
}

/* The SLJIT condition of a LIR compare (JIT_LIR_COND_* in aux), or -1. */
static sljit_s32 lir_compare_condition(uint32_t aux, bool floating) {
    RegOpcode cmp;
    switch(aux) {
        case JIT_LIR_COND_EQ: cmp = RBC_CMP_EQ; break;
        case JIT_LIR_COND_NE: cmp = RBC_CMP_NE; break;
        case JIT_LIR_COND_LT: cmp = RBC_CMP_LT; break;
        case JIT_LIR_COND_LE: cmp = RBC_CMP_LE; break;
        case JIT_LIR_COND_GT: cmp = RBC_CMP_GT; break;
        case JIT_LIR_COND_GE: cmp = RBC_CMP_GE; break;
        default: return -1;
    }
    return floating ? float_compare_condition(cmp) : compare_condition(cmp);
}

/* An int comparison of a compare chain: lhs cond rhs. */
typedef struct TinyChainCompare {
    sljit_s32 cond;
    sljit_s32 lhs, rhs;
    sljit_sw lhsw, rhsw;
} TinyChainCompare;

/* The flags an integer compare for `cond` sets. */
static sljit_s32 compare_flags(sljit_s32 cond) {
    return cond <= SLJIT_NOT_ZERO ? SLJIT_SET_Z : SLJIT_SET(cond & 0xfe);
}

/* An immediate goes second (as SLJIT encodes it best): swap, mirroring the condition. */
static void chain_compare_normalize(TinyChainCompare* cmp) {
    if(cmp->lhs != SLJIT_IMM || cmp->rhs == SLJIT_IMM) return;
    switch(cmp->cond) {
        case SLJIT_SIG_LESS: cmp->cond = SLJIT_SIG_GREATER; break;
        case SLJIT_SIG_LESS_EQUAL: cmp->cond = SLJIT_SIG_GREATER_EQUAL; break;
        case SLJIT_SIG_GREATER: cmp->cond = SLJIT_SIG_LESS; break;
        case SLJIT_SIG_GREATER_EQUAL: cmp->cond = SLJIT_SIG_LESS_EQUAL; break;
        default: break;
    }
    const sljit_s32 r = cmp->lhs;
    const sljit_sw rw = cmp->lhsw;
    cmp->lhs = cmp->rhs;
    cmp->lhsw = cmp->rhsw;
    cmp->rhs = r;
    cmp->rhsw = rw;
}

/* Region block `cb`, reached only from block `pred`, holding nothing but an
 * int compare and the branch on it: the comparison and its targets. Its
 * operands are registers, constants or spill slots, readable whatever the
 * earlier comparisons gave. */
static bool chain_block(const JitLirFunction* lir, int cb, int pred, TinyChainCompare* cmp,
                        uint32_t* if_true, uint32_t* if_false) {
    if(cb < 0 || cb >= lir->blocks.length) return false;
    const JitLirBlock* block = c11__at(JitLirBlock, &lir->blocks, cb);
    if(block->predecessors.length != 1 ||
       c11__getitem(JitLirBlockId, &block->predecessors, 0) != (JitLirBlockId)pred)
        return false;
    const JitLirInst* insts[2];
    int n = 0;
    c11__foreach(JitLirInst, &block->insts, inst) {
        /* A SAFEPOINT only keeps values alive; it emits nothing. */
        if(inst->removed || inst->op == JIT_LIR_NOP || inst->op == JIT_LIR_SAFEPOINT) continue;
        if(n == 2) return false;
        insts[n++] = inst;
    }
    if(n != 2) return false;
    const JitLirInst* compare = insts[0];
    const JitLirInst* branch = insts[1];
    if(compare->op != JIT_LIR_CMP_I64 || (compare->flags & TINYJIT_LIR_FUSED_COMPARE) == 0u ||
       compare->defs.count != 1 || compare->uses.count != 2 || compare->state != JIT_INVALID_LIR_STATE ||
       branch->op != JIT_LIR_BRANCH || branch->uses.count != 1 ||
       branch->source.bytecode_ip != compare->source.bytecode_ip ||
       !lir_same_operand(jit_lir_inst_uses(lir, branch)[0], jit_lir_inst_defs(lir, compare)[0]))
        return false;
    const JitLirOperand* uses = jit_lir_inst_uses(lir, compare);
    cmp->cond = lir_compare_condition(compare->aux, false);
    if(cmp->cond < 0 || !lir_source(lir, uses[0], &cmp->lhs, &cmp->lhsw) ||
       !lir_source(lir, uses[1], &cmp->rhs, &cmp->rhsw))
        return false;
    *if_true = branch->target;
    *if_false = branch->target2;
    return true;
}

/*
 * An int compare-branch ending block b, and the compare-branch blocks laid
 * out after it that only the chain reaches, as one condition: `a < b and
 * c < d`, `x == 1 or x == 5`. While "go to x if cond, else on to the next
 * block" and that block goes to x on one of its outcomes, CCMP folds its
 * comparison in (compared only when cond does not hold, else the flags say
 * "x"); one jump leaves at the end. False (nothing emitted) when b + 1 is no
 * such block.
 */
static bool emit_compare_chain(TinyJitEmitter* out, const JitLirFunction* lir, int b, TinyChainCompare first,
                               uint32_t if_true, uint32_t if_false) {
    struct sljit_compiler* c = out->compiler;
    sljit_s32 cond = first.cond;
    uint32_t x = if_true, w = if_false;
    int next = b + 1;
    TinyChainCompare cmp;
    uint32_t t, f;
    if(w != (uint32_t)next) {
        if(x != (uint32_t)next || invert_condition(cond) < 0) return false;
        cond = invert_condition(cond);
        x = if_false;
        w = if_true;
    }
    if(!chain_block(lir, next, b, &cmp, &t, &f) || (t != x && f != x)) return false;
    /* `first` keeps its own orientation: only the jump condition changed. */
    first.cond = cond;
    chain_compare_normalize(&first);
    cond = first.cond;
    sljit_emit_op2u(c, SLJIT_SUB | compare_flags(cond), first.lhs, first.lhsw, first.rhs, first.rhsw);
    for(;;) {
        /* Block `next` (= w) goes to t or f; one of them is x. */
        uint32_t rest = f;
        if(t != x) {
            cmp.cond = invert_condition(cmp.cond);
            rest = t;
        }
        chain_compare_normalize(&cmp);
        const sljit_s32 skip = invert_condition(cond);
        if(cmp.cond < 0 || skip < 0) {
            out->failed = true;
            return false;
        }
        sljit_emit_ccmp(c, SLJIT_SUB | compare_flags(cmp.cond), skip, cmp.cond, cmp.lhs, cmp.lhsw,
                        cmp.rhs, cmp.rhsw);
        cond = cmp.cond;
        w = rest;
        out->chain_end = next;
        const int pred = next++;
        /* Continue with the block now laid out next, if the chain reaches it. */
        uint32_t nx = x, nw = w;
        sljit_s32 ncond = cond;
        if(nw != (uint32_t)next) {
            if(nx != (uint32_t)next || invert_condition(ncond) < 0) break;
            ncond = invert_condition(ncond);
            nx = w;
            nw = x;
        }
        if(!chain_block(lir, next, pred, &cmp, &t, &f) || (t != nx && f != nx)) break;
        cond = ncond;
        x = nx;
        w = nw;
    }
    /* Go to x if cond, else to w; the next block emitted is `next`. */
    if(x == (uint32_t)next) {
        if(!block_jump(out, sljit_emit_jump(c, invert_condition(cond)), w)) return false;
    } else {
        if(!block_jump(out, sljit_emit_jump(c, cond), x)) return false;
        if(w != (uint32_t)next && !block_jump(out, sljit_emit_jump(c, SLJIT_JUMP), w)) return false;
    }
    return true;
}

/* INPUT's value once its type was checked: the payload of register aux. */
static void emit_input_payload(struct sljit_compiler* c, const JitLirFunction* lir, const JitLirInst* inst) {
    const JitLirOperand def = jit_lir_inst_defs(lir, inst)[0];
    const sljit_s32 dst = lir_phys_reg(def);
    if(preg_is_fpr(def.as.preg)) {
        sljit_emit_fop1(c, inst->aux2 == tp_int ? SLJIT_CONV_F64_FROM_SW : SLJIT_MOV_F64, dst, 0, SLJIT_MEM1(SLJIT_S0),
                        field_offset(inst->aux, offsetof(py_TValue, _f64)));
    } else {
        sljit_emit_op1(c, SLJIT_MOV, dst, 0, SLJIT_MEM1(SLJIT_S0), field_offset(inst->aux, offsetof(py_TValue, _i64)));
    }
}

/* An INPUT whose check can join a chain: a register's type, or the type_version. */
static bool chain_input(const JitLirInst* inst) {
    return inst->op == JIT_LIR_INPUT && inst->defs.count == 1 && inst->aux < TINYJIT_MAX_REGS &&
           inst->aux2 != TINYJIT_RAW_WORD0 && inst->aux2 != TINYJIT_RAW_WORD1;
}

/*
 * Consecutive checked INPUTs of one PC and state leave through the same
 * exit: their checks (frame and TinyJitRun loads only, valid whatever an
 * earlier check found) chain by CCMP into one jump, then their payloads
 * load in order. The last INPUT emitted, or NULL when `first` has no partner.
 */
static const JitLirInst* emit_input_chain(TinyJitEmitter* out, const JitLirFunction* lir, const JitLirBlock* block,
                                          const JitLirInst* first, int pc) {
    struct sljit_compiler* c = out->compiler;
    const JitLirInst* end = (const JitLirInst*)block->insts.data + block->insts.length;
    const JitLirInst* members[8];
    int count = 0;
    for(const JitLirInst* inst = first; inst < end && count < 8; inst++) {
        if(inst->removed || inst->op == JIT_LIR_NOP) continue;
        if(!chain_input(inst) || inst->source.bytecode_ip != first->source.bytecode_ip || inst->state != first->state ||
           lir_phys_reg(jit_lir_inst_defs(lir, inst)[0]) < 0)
            break;
        members[count++] = inst;
    }
    if(count < 2) return NULL;
    for(int k = 0; k < count; k++) {
        const JitLirInst* inst = members[k];
        sljit_sw expected;
        if(inst->aux2 == TINYJIT_VERSION_CHECK) {
            sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S1), RUN_FIELD(type_version));
            expected = (sljit_sw)tinypy_current_vm->type_version;
        } else {
            sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0),
                           field_offset(inst->aux, offsetof(py_TValue, type)));
            expected = (sljit_sw)inst->aux2;
        }
        if(k == 0) sljit_emit_op2u(c, SLJIT_SUB | SLJIT_SET_Z, SLJIT_R0, 0, SLJIT_IMM, expected);
        else sljit_emit_ccmp(c, SLJIT_SUB | SLJIT_SET_Z, SLJIT_EQUAL, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, expected);
    }
    emit_guard_exit(out, sljit_emit_jump(c, SLJIT_NOT_EQUAL), pc);
    for(int k = 0; k < count; k++)
        if(members[k]->aux2 != TINYJIT_VERSION_CHECK) emit_input_payload(c, lir, members[k]);
    return members[count - 1];
}

static bool emit_lir_block(TinyJitEmitter* out, const TinyJitIsland* island, int b) {
    const JitLirFunction* lir = &island->lir;
    struct sljit_compiler* c = out->compiler;
    const JitLirBlock* block = c11__at(JitLirBlock, &lir->blocks, b);
    const JitLirInst* skip = NULL; /* emitted with an earlier instruction, up to here */
    c11__foreach(JitLirInst, &block->insts, inst) {
        if(inst->removed || inst->op == JIT_LIR_NOP || (skip != NULL && inst <= skip)) continue;
        /* Phi copies, split critical edges and the spill code around them carry
         * no source PC; none of them can fail. */
        const bool synthetic = inst->source.bytecode_ip < 0;
        const int pc = synthetic ? island->first_pc : inst->source.bytecode_ip;
        if(pc < island->first_pc || pc >= island->last_pc) return false;
        if(!synthetic && out->blocks[pc] == NULL) {
            out->blocks[pc] = sljit_emit_label(c);
            if(out->blocks[pc] == NULL) return false;
        }
        const JitLirOperand* defs = jit_lir_inst_defs(lir, inst);
        const JitLirOperand* uses = jit_lir_inst_uses(lir, inst);
        out->last_lir_op = (int)inst->op;
        /* Emitted by the instruction after it (a bit test or a bit field). */
        if((inst->flags & TINYJIT_LIR_FOLDED) != 0u && lir_fold_pair(lir, block, inst, lir_next_inst(block, inst)))
            continue;
        switch(inst->op) {
            case JIT_LIR_RETURN:
                /* aux 0: an island's end, falling through; otherwise a region exit. */
                if(inst->aux != 0) emit_branch(out, pc, (int)inst->aux - 1);
                if(out->failed) return false;
                continue;
            case JIT_LIR_JUMP:
                if((int)inst->target != b + 1 && (int)lir_jump_target(lir, inst->target) != b + 1 &&
                   !block_jump(out, sljit_emit_jump(c, SLJIT_JUMP), inst->target))
                    return false;
                continue;
            case JIT_LIR_BRANCH: {
                sljit_s32 src;
                sljit_sw srcw;
                if(inst->uses.count != 1 || !lir_source(lir, uses[0], &src, &srcw)) return false;
                if(src == SLJIT_IMM) {
                    const uint32_t taken = srcw != 0 ? inst->target : inst->target2;
                    if((int)taken != b + 1 && !block_jump(out, sljit_emit_jump(c, SLJIT_JUMP), taken))
                        return false;
                    continue;
                }
                if(!block_jump(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, src, srcw, SLJIT_IMM, 0), inst->target))
                    return false;
                if((int)inst->target2 != b + 1 &&
                   !block_jump(out, sljit_emit_jump(c, SLJIT_JUMP), inst->target2))
                    return false;
                continue;
            }
            case JIT_LIR_COPY:
                if(!emit_lir_copy(out, lir, inst)) return false;
                continue;
            case JIT_LIR_SAFEPOINT: /* keep-alive marker of a raising operation */
                continue;
            default: break;
        }
        /* Guards of an instruction with deferred writes leave through a stub. */
        const bool stubbed = inst->state != JIT_INVALID_LIR_STATE;
        out->island_exits.count = 0;
        out->exit_restore.op = 0;
        out->guard_sink = stubbed ? &out->island_exits : NULL;
        if(inst->op == JIT_LIR_POLL) {
            sljit_emit_op2(c, SLJIT_SUB | SLJIT_SET_Z, TINYJIT_FUEL, 0, TINYJIT_FUEL, 0, SLJIT_IMM, 1);
            emit_guard_exit(out, sljit_emit_jump(c, SLJIT_ZERO), pc);
            if(inst->aux == 1u) {
                /* A region that allocates: leave once a collection is due, so the
                 * interpreter's next safepoint runs it (allocation never collects). */
                sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S1), RUN_FIELD(vm));
                sljit_emit_op1(c, SLJIT_MOV_U8, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0), offsetof(VM, heap.gc_enabled));
                struct sljit_jump* disabled = sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R1, 0, SLJIT_IMM, 0);
                sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0), offsetof(VM, heap.gc_counter));
                emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_GREATER_EQUAL, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0),
                                                    offsetof(VM, heap.gc_threshold)), pc);
                struct sljit_label* enabled_done = sljit_emit_label(c);
                if(disabled == NULL || enabled_done == NULL) return false;
                sljit_set_label(disabled, enabled_done);
            }
        } else if(inst->op == JIT_LIR_RUNTIME) {
            if(inst->imm.u64 == TINYJIT_INLINE_SITE) {
                if(inst->defs.count != 0 || inst->uses.count != 0 ||
                   !emit_mir_inline_guard(out, island, pc)) return false;
            } else if(inst->imm.u64 == TINYJIT_EFFECT_SITE) {
                if(inst->defs.count != 0 || inst->uses.count != 0 ||
                   !emit_lir_effect(out, pc)) return false;
            } else if(inst->imm.u64 == TINYJIT_TRUTH_SITE) {
                if(inst->defs.count != 1 || inst->uses.count != 0) return false;
                const sljit_s32 dst = lir_phys_reg(defs[0]);
                if(dst < 0) return false;
                emit_truthy_input(out, inst->aux, pc);
                sljit_emit_op1(c, SLJIT_MOV, dst, 0, SLJIT_R0, 0);
            } else if(inst->aux3 == (uint32_t)JIT_OP_ITER_NEXT) {
                if(!emit_region_iter_next(out, lir, inst, pc)) return false;
            } else if(inst->aux3 == (uint32_t)JIT_OP_FLOORDIV_F64 ||
                      inst->aux3 == (uint32_t)JIT_OP_MOD_F64 || inst->aux3 == (uint32_t)JIT_OP_POW_F64) {
                if(!emit_region_float_divmod(out, lir, inst, pc)) return false;
            } else if(inst->aux3 == (uint32_t)JIT_OP_GLOBAL_SLOT) {
                if(!emit_region_global_slot(out, island, inst, pc)) return false;
            } else if(inst->aux3 == (uint32_t)JIT_OP_INLINE_CHECK) {
                if(!emit_region_inline_check(out, inst, pc)) return false;
            } else if(inst->aux3 == (uint32_t)JIT_OP_CHECK_METHOD) {
                if(!emit_region_check_method(out, island, inst, pc)) return false;
            } else if(inst->aux3 == (uint32_t)JIT_OP_LOAD_FIELD) {
                if(!emit_region_load_field(out, island, lir, inst, pc)) return false;
            } else if(inst->aux3 == (uint32_t)JIT_OP_UNPACK_CHECK) {
                if(!emit_region_unpack_check(out, lir, inst, pc)) return false;
            } else if(inst->aux3 == (uint32_t)JIT_OP_CHECK_TYPE) {
                const bool global = (inst->aux & 0x100u) != 0;
                if(inst->defs.count != 0 || inst->uses.count != 0 ||
                   (global ? (inst->aux & 0xFFu) >= TINYJIT_REGION_MAX_GLOBALS || inst->aux > 0x1FFu
                           : inst->aux >= TINYJIT_MAX_REGS))
                    return false;
                emit_receiver_load(c, SLJIT_MOV_S16, inst->aux, offsetof(py_TValue, type));
                emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R1, 0, SLJIT_IMM, (sljit_sw)inst->imm.u32), pc);
            } else if(inst->aux3 == (uint32_t)JIT_OP_CONSTRUCT) {
                if(!emit_region_construct(out, island, lir, inst, pc)) return false;
            } else if(inst->aux3 == (uint32_t)JIT_OP_MATERIALIZE) {
                if(!emit_region_materialize(out, island, lir, inst)) return false;
            } else if(inst->aux3 == (uint32_t)JIT_OP_LOAD_SLOT) {
                if(!emit_region_load_slot(out, lir, inst, pc)) return false;
            } else if(inst->aux3 == (uint32_t)JIT_OP_STORE_SLOT) {
                if(!emit_region_store_slot(out, lir, inst)) return false;
            } else if(inst->aux3 == (uint32_t)JIT_OP_RANGE_LOAD) {
                if(!emit_region_range_load(out, lir, inst, pc)) return false;
            } else if(inst->aux3 == (uint32_t)JIT_OP_RANGE_BOUND) {
                if(!emit_region_range_bound(out, lir, inst, pc)) return false;
            } else if(inst->aux3 == (uint32_t)JIT_OP_RANGE_VAR_SYNC) {
                if(!emit_region_range_var_sync(out, lir, inst)) return false;
            } else if(inst->aux3 == (uint32_t)JIT_OP_ITEM_ADDR) {
                if(!emit_region_item_addr(out, lir, inst, pc)) return false;
            } else if(inst->aux3 == (uint32_t)JIT_OP_ITEM_DATA) {
                if(!emit_region_item_data(out, lir, inst, pc)) return false;
            } else if(inst->aux3 == (uint32_t)JIT_OP_ITEM_LENGTH) {
                if(!emit_region_item_length(out, lir, inst)) return false;
            } else if(inst->aux3 == (uint32_t)JIT_OP_ITEM_LOAD) {
                if(!emit_region_item_load(out, lir, inst, pc)) return false;
            } else if(inst->aux3 == (uint32_t)JIT_OP_ITEM_STORE) {
                if(!emit_region_item_store(out, lir, inst, pc)) return false;
            } else if(inst->aux3 == (uint32_t)JIT_OP_TRUTH) {
                if(!emit_region_truth(out, lir, inst, pc)) return false;
            } else if(inst->aux3 == (uint32_t)JIT_OP_DICT_NEXT) {
                if(!emit_region_dict_next(out, lir, inst)) return false;
            } else if(inst->aux3 == (uint32_t)JIT_OP_DICT_FIND) {
                if(!emit_region_dict_find(out, lir, inst, pc)) return false;
            } else if(inst->aux3 == (uint32_t)JIT_OP_SELECT) {
                if(!emit_region_select(out, lir, inst)) return false;
            } else if(inst->aux3 == (uint32_t)JIT_OP_RANGE_STORE) {
                if(inst->defs.count != 0 || inst->uses.count != 1 ||
                   !emit_range_current_write(out, lir, uses[0], inst->aux, inst->imm.u32, 0, 0))
                    return false;
            } else {
                return false;
            }
        } else if(inst->op == JIT_LIR_INPUT) {
            if(inst->defs.count != 1 || inst->aux >= TINYJIT_MAX_REGS) return false;
            const sljit_s32 dst = lir_phys_reg(defs[0]);
            if(dst < 0) return false;
            const bool fpr = preg_is_fpr(defs[0].as.preg);
            if(chain_input(inst) && sljit_has_cpu_feature(SLJIT_HAS_CCMP) == 1) {
                const JitLirInst* last = emit_input_chain(out, lir, block, inst, pc);
                if(out->failed) return false;
                if(last != NULL) {
                    skip = last;
                    goto instruction_done;
                }
            }
            if(inst->aux2 == TINYJIT_VERSION_CHECK) {
                /* Canonical methods were checked at this type_version (compile time). */
                emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_MEM1(SLJIT_S1), RUN_FIELD(type_version),
                                                    SLJIT_IMM, (sljit_sw)tinypy_current_vm->type_version), pc);
                goto instruction_done;
            }
            if(inst->aux2 == TINYJIT_RAW_WORD0 || inst->aux2 == TINYJIT_RAW_WORD1) {
                /* A raw word of a register carried through a loop region: no check. */
                const sljit_sw at = field_offset(inst->aux, inst->aux2 == TINYJIT_RAW_WORD0 ? 0 : offsetof(py_TValue, _i64));
                if(fpr) sljit_emit_fop1(c, SLJIT_MOV_F64, dst, 0, SLJIT_MEM1(SLJIT_S0), at);
                else sljit_emit_op1(c, SLJIT_MOV, dst, 0, SLJIT_MEM1(SLJIT_S0), at);
                goto instruction_done;
            }
            /* R0/R1 are reserved emitters; they cannot hold colored values. */
            sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R0, 0,
                           SLJIT_MEM1(SLJIT_S0), field_offset(inst->aux, offsetof(py_TValue, type)));
            emit_guard_exit(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0,
                                                SLJIT_IMM, inst->aux2), pc);
            if(preg_is_fpr(defs[0].as.preg)) {
                sljit_emit_fop1(c, inst->aux2 == tp_int ? SLJIT_CONV_F64_FROM_SW : SLJIT_MOV_F64,
                                dst, 0, SLJIT_MEM1(SLJIT_S0),
                                field_offset(inst->aux, offsetof(py_TValue, _f64)));
            } else {
                sljit_emit_op1(c, SLJIT_MOV, dst, 0, SLJIT_MEM1(SLJIT_S0),
                               field_offset(inst->aux, offsetof(py_TValue, _i64)));
            }
        } else if(inst->op == JIT_LIR_NOT_BOOL) {
            /* A bool is 0 or 1. */
            if(inst->defs.count != 1 || inst->uses.count != 1) return false;
            const sljit_s32 dst = lir_phys_reg(defs[0]);
            sljit_s32 src;
            sljit_sw srcw;
            if(dst < 0 || !lir_source(lir, uses[0], &src, &srcw)) return false;
            if(src == SLJIT_IMM) sljit_emit_op1(c, SLJIT_MOV, dst, 0, SLJIT_IMM, srcw == 0);
            else sljit_emit_op2(c, SLJIT_XOR, dst, 0, src, srcw, SLJIT_IMM, 1);
        } else if(inst->op == JIT_LIR_NOT_I64) {
            if(inst->defs.count != 1 || inst->uses.count != 1) return false;
            const sljit_s32 dst = lir_phys_reg(defs[0]);
            sljit_s32 src;
            sljit_sw srcw;
            if(dst < 0 || !lir_source(lir, uses[0], &src, &srcw)) return false;
            if(src == SLJIT_IMM)
                sljit_emit_op1(c, SLJIT_MOV, dst, 0, SLJIT_IMM, ~srcw);
            else
                sljit_emit_op2(c, SLJIT_XOR, dst, 0, src, srcw, SLJIT_IMM, -1);
        } else if(inst->op == JIT_LIR_NEG_I64 || inst->op == JIT_LIR_NEG_F64) {
            if(inst->defs.count != 1 || inst->uses.count != 1) return false;
            const sljit_s32 dst = lir_phys_reg(defs[0]);
            sljit_s32 src;
            sljit_sw srcw;
            if(dst < 0 || !lir_source(lir, uses[0], &src, &srcw)) return false;
            if(inst->op == JIT_LIR_NEG_F64) {
                sljit_emit_fop1(c, SLJIT_NEG_F64, dst, 0, src, srcw);
            } else if(inst->imm.u32 == TINYJIT_INT_WRAPS) {
                sljit_emit_op2(c, SLJIT_SUB, dst, 0, SLJIT_IMM, 0, src, srcw); /* never INT64_MIN (ranges) */
            } else {
                /* INT64_MIN overflows: the interpreter computes it. */
                sljit_emit_op2(c, SLJIT_SUB | SLJIT_SET_OVERFLOW, dst, 0, SLJIT_IMM, 0, src, srcw);
                emit_guard_exit(out, sljit_emit_jump(c, SLJIT_OVERFLOW), pc);
            }
        } else if(inst->op == JIT_LIR_I64_TO_F64) {
            if(inst->defs.count != 1 || inst->uses.count != 1) return false;
            const sljit_s32 dst = lir_phys_reg(defs[0]);
            sljit_s32 src;
            sljit_sw srcw;
            if(dst < 0 || !lir_source(lir, uses[0], &src, &srcw)) return false;
            if(src == SLJIT_IMM) {
                sljit_emit_fset64(c, dst, (sljit_f64)srcw);
            } else {
                sljit_emit_fop1(c, SLJIT_CONV_F64_FROM_SW, dst, 0, src, srcw);
            }
        } else if(inst->op == JIT_LIR_CONST_F64) {
            if(inst->defs.count != 1) return false;
            sljit_s32 dst = lir_phys_reg(defs[0]);
            if(dst < 0) return false;
            sljit_emit_fset64(c, dst, inst->imm.f64);
        } else if(inst->op == JIT_LIR_CONST_I64) {
            /* A constant kept in a register (region_divmod_magic); the others became immediates. */
            if(inst->defs.count != 1) return false;
            sljit_s32 dst = lir_phys_reg(defs[0]);
            if(dst < 0) return false;
            sljit_emit_op1(c, SLJIT_MOV, dst, 0, SLJIT_IMM, (sljit_sw)inst->imm.i64);
        } else if(inst->op == JIT_LIR_SPILL_LOAD) {
            if(inst->defs.count != 1 || inst->uses.count != 1) return false;
            sljit_s32 src;
            sljit_sw srcw;
            const sljit_s32 dst = lir_phys_reg(defs[0]);
            if(dst < 0 || !lir_source(lir, uses[0], &src, &srcw)) return false;
            if(preg_is_fpr(defs[0].as.preg))
                sljit_emit_fop1(c, SLJIT_MOV_F64, dst, 0, src, srcw);
            else
                sljit_emit_op1(c, SLJIT_MOV, dst, 0, src, srcw);
        } else if(inst->op == JIT_LIR_SPILL_STORE) {
            if(inst->defs.count != 0 || inst->uses.count != 2 ||
               uses[0].kind != JIT_LIR_OPERAND_STACK_SLOT) return false;
            sljit_s32 src;
            sljit_sw srcw;
            if(!lir_source(lir, uses[1], &src, &srcw)) return false;
            const JitStackSlot* slot = c11__at(JitStackSlot, &lir->stack_slots,
                                                uses[0].as.stack_slot);
            if(uses[1].kind == JIT_LIR_OPERAND_PREG && preg_is_fpr(uses[1].as.preg))
                sljit_emit_fop1(c, SLJIT_MOV_F64, SLJIT_MEM1(SLJIT_SP), slot->offset, src, srcw);
            else
                sljit_emit_op1(c, SLJIT_MOV, SLJIT_MEM1(SLJIT_SP), slot->offset, src, srcw);
        } else if(inst->op == JIT_LIR_CMP_I64 || inst->op == JIT_LIR_CMP_F64) {
            if(inst->defs.count != 1 || inst->uses.count != 2) return false;
            const sljit_s32 dst = lir_phys_reg(defs[0]);
            sljit_s32 lhs, rhs;
            sljit_sw lhsw, rhsw;
            if(dst < 0 || !lir_source(lir, uses[0], &lhs, &lhsw) ||
               !lir_source(lir, uses[1], &rhs, &rhsw)) return false;
            const bool floating = inst->op == JIT_LIR_CMP_F64;
            if(floating && rhs == SLJIT_IMM) {
                sljit_emit_fset64(c, SLJIT_FR0, (sljit_f64)rhsw);
                rhs = SLJIT_FR0;
                rhsw = 0;
            }
            sljit_s32 cond = lir_compare_condition(inst->aux, floating);
            if(cond < 0) return false;
            const JitLirInst* branch = lir_fused_branch(lir, block, inst);
            /* (x & mask) or x % 2**k against zero: the AND folded in, x tested. */
            const JitLirInst* masked = NULL;
            if(branch != NULL && (inst->flags & TINYJIT_LIR_MASK_TEST) != 0u) {
                masked = lir_prev_inst(block, inst);
                if(!lir_fold_pair(lir, block, masked, inst)) masked = NULL;
            }
            if(branch != NULL && masked == NULL && !floating && island->lir.blocks.length > 1 &&
               sljit_has_cpu_feature(SLJIT_HAS_CCMP) == 1) {
                const TinyChainCompare first = {cond, lhs, rhs, lhsw, rhsw};
                if(emit_compare_chain(out, &island->lir, b, first, branch->target, branch->target2)) {
                    skip = branch;
                    goto instruction_done;
                }
                if(out->failed) return false;
            }
            if(branch != NULL) {
                uint32_t target = branch->target, other = branch->target2;
                if((int)target == b + 1) {
                    /* Fall into the taken block: jump away on the inverse. */
                    const sljit_s32 inverse = floating ? (cond ^ 1) : invert_condition(cond);
                    if(inverse < 0) return false;
                    cond = inverse;
                    target = other;
                    other = (uint32_t)(b + 1);
                }
                struct sljit_jump* taken;
                if(masked != NULL) {
                    sljit_s32 src;
                    sljit_sw srcw;
                    const JitLirOperand* by = jit_lir_inst_uses(lir, masked);
                    if(!lir_source(lir, by[0], &src, &srcw) || by[1].kind != JIT_LIR_OPERAND_IMM_I64) return false;
                    const uint64_t mask = masked->op == JIT_LIR_MOD_I64 ? (uint64_t)by[1].as.i64 - 1u
                                                                       : (uint64_t)by[1].as.i64;
                    const sljit_s32 zero = cond == SLJIT_EQUAL ? SLJIT_ZERO : SLJIT_NOT_ZERO;
                    if(mask != 0u && (mask & (mask - 1u)) == 0u) {
                        taken = sljit_emit_bit_jump(c, zero, src, srcw, __builtin_ctzll(mask)); /* TBZ / TBNZ */
                    } else {
                        sljit_emit_op2u(c, SLJIT_AND | SLJIT_SET_Z, src, srcw, SLJIT_IMM, (sljit_sw)mask); /* TST */
                        taken = sljit_emit_jump(c, zero);
                    }
                } else if(!floating && rhs == SLJIT_IMM && rhsw == 0 && lhs != SLJIT_IMM &&
                          (cond == SLJIT_SIG_LESS || cond == SLJIT_SIG_GREATER_EQUAL)) {
                    /* The sign bit (AArch64: TBNZ / TBZ #63). */
                    taken = sljit_emit_bit_jump(c, cond == SLJIT_SIG_LESS ? SLJIT_NOT_ZERO : SLJIT_ZERO, lhs, lhsw, 63);
                } else {
                    taken = floating ? sljit_emit_fcmp(c, cond, lhs, lhsw, rhs, rhsw)
                                     : sljit_emit_cmp(c, cond, lhs, lhsw, rhs, rhsw);
                }
                if(!block_jump(out, taken, target)) return false;
                if((int)other != b + 1 && !block_jump(out, sljit_emit_jump(c, SLJIT_JUMP), other)) return false;
                skip = branch;
                goto instruction_done;
            }
            emit_compare_flag(c, floating, cond, dst, lhs, lhsw, rhs, rhsw);
        } else if(inst->op == JIT_LIR_SYNC_STATE) {
            const bool conditional = (inst->imm.i64 & (sljit_sw)(TINYJIT_STORE_IF_FLAG >> 8)) != 0;
            if(inst->defs.count != 0 || inst->uses.count != (conditional ? 2u : 1u) ||
               inst->aux >= TINYJIT_MAX_REGS || inst->aux2 > 7u || (conditional && inst->aux2 != 0u)) return false;
            emit_scalar_alias_clear(out, inst->aux);
            if(inst->aux2 == 7u) {
                emit_template(c, inst->aux, py_NIL());
                continue;
            }
            if(inst->aux2 == 3u) {
                emit_copy_value(c, inst->aux, (unsigned)inst->imm.i64);
                continue;
            }
            struct sljit_jump* skip = NULL;
            if(conditional) {
                /* A lazily carried local, written only once the loop iterated. */
                sljit_s32 flag;
                sljit_sw flagw;
                if(!lir_source(lir, uses[1], &flag, &flagw)) return false;
                if(flag == SLJIT_IMM && flagw == 0) continue;
                if(flag != SLJIT_IMM) skip = sljit_emit_cmp(c, SLJIT_EQUAL, flag, flagw, SLJIT_IMM, 0);
            }
            if(!emit_deferred_write(out, lir, uses[0], inst->aux, inst->aux2)) return false;
            if(skip != NULL) {
                struct sljit_label* done = sljit_emit_label(c);
                if(done == NULL) return false;
                sljit_set_label(skip, done);
            }
        } else if(inst->op >= JIT_LIR_ADD_F64 && inst->op <= JIT_LIR_DIV_F64) {
            if(inst->defs.count != 1 || inst->uses.count != 2) return false;
            const sljit_s32 dst = lir_phys_reg(defs[0]);
            sljit_s32 lhs, rhs;
            sljit_sw lhsw, rhsw;
            if(dst < 0 || !lir_source(lir, uses[0], &lhs, &lhsw) ||
               !lir_source(lir, uses[1], &rhs, &rhsw)) return false;
            if(rhs == SLJIT_IMM) {
                sljit_emit_fset64(c, SLJIT_FR0, (sljit_f64)rhsw);
                rhs = SLJIT_FR0;
                rhsw = 0;
            }
            sljit_s32 operation;
            switch(inst->op) {
                case JIT_LIR_ADD_F64: operation = SLJIT_ADD_F64; break;
                case JIT_LIR_SUB_F64: operation = SLJIT_SUB_F64; break;
                case JIT_LIR_MUL_F64: operation = SLJIT_MUL_F64; break;
                default:
                    operation = SLJIT_DIV_F64;
                    /* Both signed zeros raise in Python; NaN must remain unordered. */
                    sljit_emit_fset64(c, SLJIT_FR1, 0.0);
                    emit_guard_exit(out, sljit_emit_fcmp(c, SLJIT_ORDERED_EQUAL,
                                                         rhs, rhsw, SLJIT_FR1, 0), pc);
                    break;
            }
            sljit_emit_fop2(c, operation, dst, 0, lhs, lhsw, rhs, rhsw);
        } else if((inst->flags & TINYJIT_LIR_EXTRACT) != 0u && lir_fold_pair(lir, block, lir_prev_inst(block, inst), inst)) {
            /* (x >> k) & (2**n - 1): bits k..k+n-1 of x (AArch64: UBFX). */
            const JitLirInst* shift = lir_prev_inst(block, inst);
            const JitLirOperand* by = jit_lir_inst_uses(lir, shift);
            const sljit_s32 dst = inst->defs.count == 1 ? lir_phys_reg(defs[0]) : -1;
            sljit_s32 src;
            sljit_sw srcw;
            if(dst < 0 || uses[1].kind != JIT_LIR_OPERAND_IMM_I64 || by[1].kind != JIT_LIR_OPERAND_IMM_I64 ||
               !lir_source(lir, by[0], &src, &srcw))
                return false;
            const int width = 64 - __builtin_clzll((uint64_t)uses[1].as.i64);
            sljit_emit_extract(c, SLJIT_EXTRACT_U, dst, src, srcw, (sljit_s32)by[1].as.i64, (sljit_s32)width);
        } else if(!emit_lir_int_binary(out, lir, inst, pc)) {
            return false;
        }
    instruction_done:
        out->guard_sink = NULL;
        if(stubbed && !add_exit_stub(out, island, inst->state, pc)) return false;
        if(out->failed || sljit_get_compiler_error(c) != SLJIT_SUCCESS) return false;
    }
    return true;
}

/*
 * Islands are one LIR block that falls through to the next bytecode; regions
 * are several blocks laid out in order, whose exits jump to the native code
 * of their target PC (polling on backward exits).
 */
static bool emit_lir_island(TinyJitEmitter* out, const TinyJitIsland* island) {
    struct sljit_compiler* c = out->compiler;
    const int block_count = island->lir.blocks.length;
    struct sljit_label* labels[TINYJIT_REGION_LIR_BLOCKS];
    if(block_count <= 0 || block_count > TINYJIT_REGION_LIR_BLOCKS) return false;
    out->block_jump_count = 0;
    /* The first PC may be a jump target even when all its work was deferred. */
    out->blocks[island->first_pc] = sljit_emit_label(c);
    if(out->blocks[island->first_pc] == NULL) return false;
    out->chain_end = -1;
    for(int b = 0; b < block_count; b++) {
        labels[b] = sljit_emit_label(c);
        if(labels[b] != NULL && b <= out->chain_end) continue; /* folded into a compare chain */
        if(labels[b] == NULL || !emit_lir_block(out, island, b)) {
            out->guard_sink = NULL;
            jit_trace(NULL, "island pc=%d: cannot emit LIR block b%d (%s)", island->first_pc, b,
                      out->last_lir_op >= 0 ? jit_lir_opcode_name((JitLirOpcode)out->last_lir_op) : "?");
            return false;
        }
    }
    out->guard_sink = NULL;
    for(uint32_t i = 0; i < out->block_jump_count; i++) {
        const TinyBlockJump* jump = &out->block_jumps[i];
        if(jump->block >= (uint32_t)block_count) return false;
        sljit_set_label(jump->jump, labels[lir_jump_target(&island->lir, jump->block)]);
    }
    /* Code reaching a side-entry PC (holes, other blocks) lands in its entry block. */
    for(uint32_t k = 0; k < island->entry_count; k++) {
        if(island->entry_blocks[k] >= (uint32_t)block_count) return false;
        out->blocks[island->entry_pcs[k]] = labels[island->entry_blocks[k]];
    }
    out->block_jump_count = 0;
    return !out->failed && sljit_get_compiler_error(c) == SLJIT_SUCCESS;
}

/* ------------------------------------------------------------------------ */
/* Control flow and non-island instructions                                  */
/* ------------------------------------------------------------------------ */

/* Bound native loops so GC, signals and profiling regain control regularly.
 * The fuel lives in S2 (free once the entry dispatched on its PC): a counter
 * in memory chained every iteration through a store and a load. */
static void emit_backedge_poll(TinyJitEmitter* out, int target) {
    struct sljit_compiler* c = out->compiler;
    sljit_emit_op2(c, SLJIT_SUB | SLJIT_SET_Z, TINYJIT_FUEL, 0, TINYJIT_FUEL, 0, SLJIT_IMM, 1);
    remember(out, sljit_emit_jump(c, SLJIT_ZERO), target, true);
}

static void emit_branch(TinyJitEmitter* out, int from, int target) {
    if(target <= from) emit_backedge_poll(out, target);
    remember(out, sljit_emit_jump(out->compiler, SLJIT_JUMP), target, false);
}

static void emit_conditionally_branch(TinyJitEmitter* out, sljit_s32 type,
                                      sljit_s32 lhs, sljit_sw lhsw,
                                      sljit_s32 rhs, sljit_sw rhsw,
                                      int from, int target) {
    struct sljit_compiler* c = out->compiler;
    if(target > from) {
        remember(out, sljit_emit_cmp(c, type, lhs, lhsw, rhs, rhsw), target, false);
        return;
    }
    struct sljit_jump* skip = sljit_emit_cmp(c, invert_condition(type),
                                             lhs, lhsw, rhs, rhsw);
    if(skip == NULL) { out->failed = true; return; }
    emit_branch(out, from, target);
    struct sljit_label* after = sljit_emit_label(c);
    if(after == NULL) { out->failed = true; return; }
    sljit_set_label(skip, after);
}

/* py_bool() of R[reg]: 1 / 0, or -1 with an exception set (the PC's error exit). */
static sljit_sw SLJIT_FUNC tinyjit_truth(TinyJitRun* run, sljit_sw pc, sljit_sw reg) {
    run->frame->ip = c11__getitem(int32_t, &run->code->source_ip, pc);
    const int truth = py_bool(&run->frame->locals[reg]);
    run->caches = (RegInlineCache*)run->code->inline_caches.data;
    run->type_version = run->vm->type_version;
    run->helper_calls++;
    return truth;
}

static sljit_sw SLJIT_FUNC tinyjit_compare_truth(TinyJitRun* run, sljit_sw pc) {
    const int truth = RegVM__jit_compare_truth(run->vm, run->frame, run->code, (int32_t)pc);
    run->caches = (RegInlineCache*)run->code->inline_caches.data;
    run->type_version = run->vm->type_version;
    run->helper_calls++;
    return truth;
}

/*
 * R0 = truth of R[reg], computed like RegVM: int and bool inline, None is
 * false, anything else (objects with __bool__/__len__, strings, floats, ...)
 * through py_bool() without leaving native code.
 */
static void emit_truthy_input(TinyJitEmitter* out, unsigned reg, int pc) {
    struct sljit_compiler* c = out->compiler;
    sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R2, 0, SLJIT_MEM1(SLJIT_S0),
                   field_offset(reg, offsetof(py_TValue, type)));
    struct sljit_jump* is_int = sljit_emit_cmp(c, SLJIT_EQUAL,
                                               SLJIT_R2, 0, SLJIT_IMM, tp_int);
    struct sljit_jump* is_none = sljit_emit_cmp(c, SLJIT_EQUAL,
                                                SLJIT_R2, 0, SLJIT_IMM, tp_NoneType);
    struct sljit_jump* not_bool = sljit_emit_cmp(c, SLJIT_NOT_EQUAL,
                                                 SLJIT_R2, 0, SLJIT_IMM, tp_bool);
    sljit_emit_op1(c, SLJIT_MOV_U8, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0),
                   field_offset(reg, offsetof(py_TValue, _bool)));
    struct sljit_jump* join_bool = sljit_emit_jump(c, SLJIT_JUMP);
    struct sljit_label* none_label = sljit_emit_label(c);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_IMM, 0);
    struct sljit_jump* join_none = sljit_emit_jump(c, SLJIT_JUMP);
    struct sljit_label* generic_label = sljit_emit_label(c);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_S1, 0);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_IMM, (sljit_sw)pc);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R2, 0, SLJIT_IMM, (sljit_sw)reg);
    sljit_emit_icall(c, SLJIT_CALL, SLJIT_ARGS3(W, P, W, W), SLJIT_IMM,
                     SLJIT_FUNC_ADDR(tinyjit_truth));
    remember_target(out, sljit_emit_cmp(c, SLJIT_SIG_LESS, SLJIT_R0, 0, SLJIT_IMM, 0),
                    pc, TINYJIT_TARGET_ERROR);
    struct sljit_jump* join_generic = sljit_emit_jump(c, SLJIT_JUMP);
    struct sljit_label* int_label = sljit_emit_label(c);
    if(is_int == NULL || is_none == NULL || not_bool == NULL || join_bool == NULL ||
       none_label == NULL || join_none == NULL || generic_label == NULL ||
       join_generic == NULL || int_label == NULL) {
        out->failed = true; return;
    }
    sljit_set_label(is_none, none_label);
    sljit_set_label(not_bool, generic_label);
    sljit_set_label(is_int, int_label);
    emit_load_int(c, reg, SLJIT_R0);
    struct sljit_label* done = sljit_emit_label(c);
    if(done == NULL) { out->failed = true; return; }
    sljit_set_label(join_bool, done);
    sljit_set_label(join_none, done);
    sljit_set_label(join_generic, done);
}

/* Load either an exact int or float as F64; return the jump to generic dispatch. */
static struct sljit_jump* emit_number_input(TinyJitEmitter* out, unsigned reg, sljit_s32 dst) {
    struct sljit_compiler* c = out->compiler;
    sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0),
                   field_offset(reg, offsetof(py_TValue, type)));
    struct sljit_jump* floating = sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, tp_float);
    struct sljit_jump* generic = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, tp_int);
    sljit_emit_fop1(c, SLJIT_CONV_F64_FROM_SW, dst, 0, SLJIT_MEM1(SLJIT_S0),
                    field_offset(reg, offsetof(py_TValue, _i64)));
    struct sljit_jump* done = sljit_emit_jump(c, SLJIT_JUMP);
    struct sljit_label* load_float = sljit_emit_label(c);
    sljit_emit_fop1(c, SLJIT_MOV_F64, dst, 0, SLJIT_MEM1(SLJIT_S0),
                    field_offset(reg, offsetof(py_TValue, _f64)));
    struct sljit_label* after = sljit_emit_label(c);
    if(floating == NULL || generic == NULL || done == NULL || load_float == NULL || after == NULL) {
        out->failed = true;
        return NULL;
    }
    sljit_set_label(floating, load_float);
    sljit_set_label(done, after);
    return generic;
}

static void emit_cmp_branch(TinyJitEmitter* out, RegOpcode op,
                            RegBytecode inst, RegBytecode ext, int pc) {
    struct sljit_compiler* c = out->compiler;
    const unsigned a = RBC_A(inst);
    const unsigned b = RBC_B(inst);
    const unsigned mode = RBC_C(inst);
    const bool imm = op == RBC_CMP_I8_BRANCH;
    const sljit_s32 condition = compare_condition(compare_from_code(mode));
    const sljit_s32 test = (mode & REG_CMP_BRANCH_TRUE) != 0
                               ? condition : invert_condition(condition);
    const int target = pc + 1 + RBC_SBX(ext);
    const int other = pc + 2 + RBC_A(ext);
    /* Ints compare without conversion. Mixed/float pairs have a second native
     * path; other operands use the interpreter's comparison in place. */
    sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0),
                   field_offset(a, offsetof(py_TValue, type)));
    struct sljit_jump* slow_a = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, tp_int);
    struct sljit_jump* slow_b = NULL;
    if(!imm) {
        sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0),
                       field_offset(b, offsetof(py_TValue, type)));
        slow_b = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, tp_int);
    }
    emit_load_int(c, a, SLJIT_R0);
    if(imm) {
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_IMM, (int8_t)b);
    } else {
        emit_load_int(c, b, SLJIT_R1);
    }
    emit_conditionally_branch(out, test, SLJIT_R0, 0, SLJIT_R1, 0, pc, target);
    emit_branch(out, pc, other);
    struct sljit_label* slow = sljit_emit_label(c);
    if(slow == NULL || slow_a == NULL || (!imm && slow_b == NULL)) {
        out->failed = true;
        return;
    }
    sljit_set_label(slow_a, slow);
    if(slow_b != NULL) sljit_set_label(slow_b, slow);
    /* The integer path above preserves all 64 bits. Only mixed/float pairs
     * reach here, matching the interpreter's conversion semantics. */
    struct sljit_jump* generic_a = emit_number_input(out, a, SLJIT_FR0);
    struct sljit_jump* generic_b = NULL;
    if(imm) sljit_emit_fset64(c, SLJIT_FR1, (sljit_f64)(int8_t)b);
    else generic_b = emit_number_input(out, b, SLJIT_FR1);
    const sljit_s32 float_condition = float_compare_condition(compare_from_code(mode));
    const sljit_s32 float_test = (mode & REG_CMP_BRANCH_TRUE) != 0
                                    ? float_condition : (float_condition ^ 1);
    struct sljit_jump* float_skip = sljit_emit_fcmp(c, float_test ^ 1,
                                                   SLJIT_FR0, 0, SLJIT_FR1, 0);
    emit_branch(out, pc, target);
    struct sljit_label* float_other = sljit_emit_label(c);
    emit_branch(out, pc, other);
    struct sljit_label* generic = sljit_emit_label(c);
    if(out->failed || float_condition < 0 || float_skip == NULL || float_other == NULL ||
       generic == NULL || generic_a == NULL || (!imm && generic_b == NULL)) {
        out->failed = true;
        return;
    }
    sljit_set_label(float_skip, float_other);
    sljit_set_label(generic_a, generic);
    if(generic_b != NULL) sljit_set_label(generic_b, generic);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_S1, 0);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_IMM, (sljit_sw)pc);
    sljit_emit_icall(c, SLJIT_CALL, SLJIT_ARGS2(W, P, W), SLJIT_IMM,
                     SLJIT_FUNC_ADDR(tinyjit_compare_truth));
    remember_target(out, sljit_emit_cmp(c, SLJIT_SIG_LESS, SLJIT_R0, 0, SLJIT_IMM, 0),
                    pc, TINYJIT_TARGET_ERROR);
    const bool branch_on_true = (mode & REG_CMP_BRANCH_TRUE) != 0;
    emit_conditionally_branch(out, branch_on_true ? SLJIT_NOT_EQUAL : SLJIT_EQUAL,
                              SLJIT_R0, 0, SLJIT_IMM, 0, pc, target);
    emit_branch(out, pc, other);
}

/*
 * FOR_ITER over a range_iterator, mirroring range_iterator__iternext() in place:
 * R[A] holds the iterator, R[A + 1] receives the next int, and an exhausted
 * iterator branches to pc + sBx. Any other iterator type is a side exit.
 */
static void emit_range_iteration(TinyJitEmitter* out, RegBytecode inst, int pc) {
    struct sljit_compiler* c = out->compiler;
    const unsigned a = RBC_A(inst);
    const int target = pc + RBC_SBX(inst);
    const sljit_sw ud = (sljit_sw)offsetof(PyObject, flex);
    const sljit_sw current = ud + (sljit_sw)offsetof(RangeIterator, current);
    const sljit_sw stop = ud + (sljit_sw)offsetof(RangeIterator, range.stop);
    const sljit_sw step = ud + (sljit_sw)offsetof(RangeIterator, range.step);

    emit_guard_type(out, a, tp_range_iterator, pc);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0),
                   field_offset(a, offsetof(py_TValue, _obj)));
    /* Userdata directly follows the header only when the object has no slots. */
    sljit_emit_op1(c, SLJIT_MOV_S32, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0),
                   (sljit_sw)offsetof(PyObject, slots));
    remember(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R1, 0, SLJIT_IMM, 0), pc, true);

    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0), current);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R2, 0, SLJIT_MEM1(SLJIT_R0), step);
    struct sljit_jump* descending = sljit_emit_cmp(c, SLJIT_SIG_LESS_EQUAL,
                                                   SLJIT_R2, 0, SLJIT_IMM, 0);
    struct sljit_jump* done_up = sljit_emit_cmp(c, SLJIT_SIG_GREATER_EQUAL,
                                                SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0), stop);
    struct sljit_jump* produce = sljit_emit_jump(c, SLJIT_JUMP);
    struct sljit_label* down = sljit_emit_label(c);
    struct sljit_jump* done_down = sljit_emit_cmp(c, SLJIT_SIG_LESS_EQUAL,
                                                  SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0), stop);
    struct sljit_label* value = sljit_emit_label(c);
    emit_store_int(c, a + 1, SLJIT_R1, 0);
    emit_range_advance(c, SLJIT_R0, SLJIT_R1, current, stop, step);
    struct sljit_jump* next = sljit_emit_jump(c, SLJIT_JUMP);
    struct sljit_label* exhausted = sljit_emit_label(c);
    if(descending == NULL || done_up == NULL || produce == NULL || down == NULL ||
       done_down == NULL || value == NULL || next == NULL || exhausted == NULL) {
        out->failed = true;
        return;
    }
    sljit_set_label(descending, down);
    sljit_set_label(produce, value);
    sljit_set_label(done_up, exhausted);
    sljit_set_label(done_down, exhausted);
    emit_branch(out, pc, target);
    struct sljit_label* after = sljit_emit_label(c);
    if(after == NULL) { out->failed = true; return; }
    sljit_set_label(next, after);
}

/* ------------------------------------------------------------------------ */
/* Shared inline caches                                                      */
/*                                                                           */
/* These read the RegVM's RegInlineCache for the site at run time and mirror */
/* reg_*_cache_apply() exactly. Any guard failure jumps to the site's slow   */
/* path, which runs the interpreter's own implementation (RegVM helper)     */
/* and may refill the cache - native code uses the refilled cache on the     */
/* very next execution. Only R0-R2 are used: no island value is live outside */
/* islands.                                                                  */
/* ------------------------------------------------------------------------ */


/* A failed IC guard runs the interpreter's implementation and stays native. */
static void ic_miss(TinyJitEmitter* out, struct sljit_jump* jump, int pc) {
    remember_target(out, jump, pc, TINYJIT_TARGET_SLOW);
}

/* R0 = &run->caches[cache index of this site]; exits unless its kind matches. */
static void emit_cache_entry(TinyJitEmitter* out, int pc, RegInlineCacheKind kind) {
    struct sljit_compiler* c = out->compiler;
    const sljit_sw offset = (sljit_sw)site_cache_index(out->code, pc) * (sljit_sw)sizeof(RegInlineCache);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S1), RUN_FIELD(caches));
    sljit_emit_op2(c, SLJIT_ADD, SLJIT_R0, 0, SLJIT_R0, 0, SLJIT_IMM, offset);
    sljit_emit_op1(c, SLJIT_MOV_U8, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0), IC_FIELD(kind));
    ic_miss(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R1, 0, SLJIT_IMM, kind), pc);
}

/* Exit unless the cache's variant byte equals `variant`. Uses R1. */
static void emit_require_variant(TinyJitEmitter* out, int pc, unsigned variant) {
    struct sljit_compiler* c = out->compiler;
    sljit_emit_op1(c, SLJIT_MOV_U8, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0), IC_FIELD(variant));
    ic_miss(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R1, 0, SLJIT_IMM, variant), pc);
}

/* Copy one py_TValue from [src + offset] to RegVM register `dst`, via R0. */
static void emit_load_value(struct sljit_compiler* c, unsigned dst, sljit_s32 src, sljit_sw offset) {
    for(size_t i = 0; i < sizeof(py_TValue); i += sizeof(uint64_t)) {
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(src), offset + (sljit_sw)i);
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_MEM1(SLJIT_S0), field_offset(dst, i), SLJIT_R0, 0);
    }
}

/*
 * Write barrier (object.h) for the heap object whose address is in `obj`, to
 * be emitted before a reference store into it: when it is UNLOGGED, clear the
 * bit and append it to this VM's remembered set. No call: a full buffer only
 * sets rs_overflow, which turns the next collection into a major one. Uses
 * `tmp`; `obj` is preserved.
 */
static void emit_write_barrier(struct sljit_compiler* c, sljit_s32 obj, sljit_s32 tmp) {
    ManagedHeap* heap = &tinypy_current_vm->heap;
    const sljit_sw marks = (sljit_sw)offsetof(PyObject, gc_marked);
    sljit_emit_op1(c, SLJIT_MOV_U8, tmp, 0, SLJIT_MEM1(obj), marks);
    sljit_emit_op2u(c, SLJIT_AND | SLJIT_SET_Z, tmp, 0, SLJIT_IMM, TINYPY_GC_UNLOGGED);
    struct sljit_jump* clean = sljit_emit_jump(c, SLJIT_ZERO);
    sljit_emit_op2(c, SLJIT_AND, tmp, 0, tmp, 0, SLJIT_IMM, (sljit_sw)(uint8_t)~TINYPY_GC_UNLOGGED);
    sljit_emit_op1(c, SLJIT_MOV_U8, SLJIT_MEM1(obj), marks, tmp, 0);
    sljit_emit_op1(c, SLJIT_MOV, tmp, 0, SLJIT_MEM0(), (sljit_sw)&heap->rs_cursor);
    struct sljit_jump* full = sljit_emit_cmp(c, SLJIT_GREATER_EQUAL, tmp, 0, SLJIT_MEM0(),
                                             (sljit_sw)&heap->rs_limit);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_MEM1(tmp), 0, obj, 0);
    sljit_emit_op2(c, SLJIT_ADD, tmp, 0, tmp, 0, SLJIT_IMM, (sljit_sw)sizeof(PyObject*));
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_MEM0(), (sljit_sw)&heap->rs_cursor, tmp, 0);
    struct sljit_jump* logged = sljit_emit_jump(c, SLJIT_JUMP);
    struct sljit_label* overflow = sljit_emit_label(c);
    sljit_emit_op1(c, SLJIT_MOV_U8, SLJIT_MEM0(), (sljit_sw)&heap->rs_overflow, SLJIT_IMM, 1);
    struct sljit_label* done = sljit_emit_label(c);
    if(clean != NULL && full != NULL && logged != NULL && overflow != NULL && done != NULL) {
        sljit_set_label(clean, done);
        sljit_set_label(logged, done);
        sljit_set_label(full, overflow);
    }
}

/* The barrier for storing RegVM register `value` into `obj`: skipped at run
 * time when that register holds a scalar (no heap reference to remember). */
static void emit_write_barrier_for(struct sljit_compiler* c, sljit_s32 obj, sljit_s32 tmp, unsigned value) {
    sljit_emit_op1(c, SLJIT_MOV_U8, tmp, 0, SLJIT_MEM1(SLJIT_S0), field_offset(value, offsetof(py_TValue, is_ptr)));
    struct sljit_jump* scalar = sljit_emit_cmp(c, SLJIT_EQUAL, tmp, 0, SLJIT_IMM, 0);
    emit_write_barrier(c, obj, tmp);
    struct sljit_label* done = sljit_emit_label(c);
    if(scalar != NULL && done != NULL) sljit_set_label(scalar, done);
}

/* Copy RegVM register `src` to [dst + offset], via R0. */static void emit_store_value(struct sljit_compiler* c, sljit_s32 dst, sljit_sw offset, unsigned src) {
    for(size_t i = 0; i < sizeof(py_TValue); i += sizeof(uint64_t)) {
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0), field_offset(src, i));
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_MEM1(dst), offset + (sljit_sw)i, SLJIT_R0, 0);
    }
}

/* R1 = run->dict; exit unless it is the cached dict at the cached version. Uses R2. */
static void emit_dict_guard(TinyJitEmitter* out, int pc, sljit_sw run_field,
                            sljit_sw guard_field, sljit_sw version_field) {
    struct sljit_compiler* c = out->compiler;
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_S1), run_field);
    /*
     * No namespace (e.g. exec() with plain dict globals): a cache whose fill
     * failed is still zeroed with guard 0, which must not "match" NULL.
     */
    ic_miss(out, sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R1, 0, SLJIT_IMM, 0), pc);
    ic_miss(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R1, 0,
                                 SLJIT_MEM1(SLJIT_R0), guard_field), pc);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R2, 0, SLJIT_MEM1(SLJIT_R1),
                   (sljit_sw)offsetof(NameDict, version));
    ic_miss(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R2, 0,
                                 SLJIT_MEM1(SLJIT_R0), version_field), pc);
}

/* R1 = dict, R0 = cache: leave the checked NameDict_KV address in R2. */
static void emit_dict_item_address(TinyJitEmitter* out, int pc, sljit_sw index_field,
                                   py_Name name) {
    struct sljit_compiler* c = out->compiler;
    sljit_emit_op1(c, SLJIT_MOV_U32, SLJIT_R2, 0, SLJIT_MEM1(SLJIT_R0), index_field);
    sljit_emit_op1(c, SLJIT_MOV_S32, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_R1),
                   (sljit_sw)offsetof(NameDict, capacity));
    ic_miss(out, sljit_emit_cmp(c, SLJIT_GREATER_EQUAL, SLJIT_R2, 0, SLJIT_R0, 0), pc);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R1),
                   (sljit_sw)offsetof(NameDict, items));
    sljit_emit_op2(c, SLJIT_MUL, SLJIT_R2, 0, SLJIT_R2, 0, SLJIT_IMM, (sljit_sw)sizeof(NameDict_KV));
    sljit_emit_op2(c, SLJIT_ADD, SLJIT_R2, 0, SLJIT_R2, 0, SLJIT_R1, 0);
    ic_miss(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_MEM1(SLJIT_R2),
                                 (sljit_sw)offsetof(NameDict_KV, key),
                                 SLJIT_IMM, (sljit_sw)(uintptr_t)name), pc);
}

static void emit_dict_item(TinyJitEmitter* out, int pc, sljit_sw index_field,
                           py_Name name, unsigned dst) {
    emit_dict_item_address(out, pc, index_field, name);
    emit_load_value(out->compiler, dst, SLJIT_R2, (sljit_sw)offsetof(NameDict_KV, value));
}

/* LOAD_GLOBAL[_IC] A, Bx: mirrors reg_global_cache_apply(). */
static void emit_load_global(TinyJitEmitter* out, const CodeObject* source,
                             RegBytecode inst, int pc) {
    struct sljit_compiler* c = out->compiler;
    const unsigned a = RBC_A(inst);
    const py_Name name = c11__getitem(py_Name, &source->names, RBC_BX(inst));
    emit_cache_entry(out, pc, REG_IC_KIND_GLOBAL);
    /* The module namespace is always validated, even for builtins. */
    emit_dict_guard(out, pc, RUN_FIELD(globals), IC_FIELD(guard0), IC_FIELD(version0));
    sljit_emit_op1(c, SLJIT_MOV_U8, SLJIT_R2, 0, SLJIT_MEM1(SLJIT_R0), IC_FIELD(variant));
    struct sljit_jump* builtin = sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R2, 0,
                                                SLJIT_IMM, REG_GLOBAL_CACHE_BUILTIN);
    ic_miss(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R2, 0,
                                 SLJIT_IMM, REG_GLOBAL_CACHE_GLOBAL), pc);
    emit_dict_item(out, pc, IC_FIELD(index0), name, a);
    struct sljit_jump* done = sljit_emit_jump(c, SLJIT_JUMP);
    struct sljit_label* builtin_label = sljit_emit_label(c);
    emit_dict_guard(out, pc, RUN_FIELD(builtins), IC_FIELD(guard1), IC_FIELD(version1));
    emit_dict_item(out, pc, IC_FIELD(index1), name, a);
    struct sljit_label* done_label = sljit_emit_label(c);
    if(builtin == NULL || done == NULL || builtin_label == NULL || done_label == NULL) {
        out->failed = true;
        return;
    }
    sljit_set_label(builtin, builtin_label);
    sljit_set_label(done, done_label);
}

/*
 * STORE_GLOBAL A, Bx: mirrors the cached path of reg_exec_store_global(). The
 * namespace guard pins the slot; the key check catches a stale index.
 */
static void emit_store_global(TinyJitEmitter* out, const CodeObject* source,
                              RegBytecode inst, int pc) {
    struct sljit_compiler* c = out->compiler;
    const unsigned a = RBC_A(inst);
    const py_Name name = c11__getitem(py_Name, &source->names, RBC_BX(inst));
    emit_cache_entry(out, pc, REG_IC_KIND_GLOBAL);
    emit_require_variant(out, pc, REG_GLOBAL_CACHE_GLOBAL);
    emit_dict_guard(out, pc, RUN_FIELD(globals), IC_FIELD(guard0), IC_FIELD(version0));
    sljit_emit_op1(c, SLJIT_MOV_U32, SLJIT_R2, 0, SLJIT_MEM1(SLJIT_R0), IC_FIELD(index0));
    sljit_emit_op1(c, SLJIT_MOV_S32, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_R1),
                   (sljit_sw)offsetof(NameDict, capacity));
    ic_miss(out, sljit_emit_cmp(c, SLJIT_GREATER_EQUAL, SLJIT_R2, 0, SLJIT_R0, 0), pc);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R1),
                   (sljit_sw)offsetof(NameDict, items));
    sljit_emit_op2(c, SLJIT_MUL, SLJIT_R2, 0, SLJIT_R2, 0, SLJIT_IMM, (sljit_sw)sizeof(NameDict_KV));
    sljit_emit_op2(c, SLJIT_ADD, SLJIT_R2, 0, SLJIT_R2, 0, SLJIT_R1, 0);
    ic_miss(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_MEM1(SLJIT_R2),
                                 (sljit_sw)offsetof(NameDict_KV, key),
                                 SLJIT_IMM, (sljit_sw)(uintptr_t)name), pc);
    emit_store_value(c, SLJIT_R2, (sljit_sw)offsetof(NameDict_KV, value), a);
}

/*
 * R0 = cache, `reg` = the instance: exit unless it is a shape-backed object of
 * the cached type at the cached type_version whose shape is cache->guard0.
 * Leaves R1 = ShapeStorage*. Uses R2.
 */
static void emit_shape_guard(TinyJitEmitter* out, int pc, unsigned reg) {
    struct sljit_compiler* c = out->compiler;
    sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_S0),
                   field_offset(reg, offsetof(py_TValue, type)));
    sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R2, 0, SLJIT_MEM1(SLJIT_R0), IC_FIELD(type));
    ic_miss(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R1, 0, SLJIT_R2, 0), pc);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_S1), RUN_FIELD(type_version));
    ic_miss(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R1, 0,
                                 SLJIT_MEM1(SLJIT_R0), IC_FIELD(version0)), pc);
    sljit_emit_op1(c, SLJIT_MOV_U8, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_S0),
                   field_offset(reg, offsetof(py_TValue, is_ptr)));
    ic_miss(out, sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R1, 0, SLJIT_IMM, 0), pc);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_S0),
                   field_offset(reg, offsetof(py_TValue, _obj)));
    sljit_emit_op1(c, SLJIT_MOV_S32, SLJIT_R2, 0, SLJIT_MEM1(SLJIT_R1),
                   (sljit_sw)offsetof(PyObject, slots));
    ic_miss(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R2, 0,
                                 SLJIT_IMM, TINYPY_OBJ_SHAPED_SLOTS), pc);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R1),
                   (sljit_sw)offsetof(PyObject, flex));
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R2, 0, SLJIT_MEM1(SLJIT_R1),
                   (sljit_sw)offsetof(ShapeStorage, shape));
    ic_miss(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R2, 0,
                                 SLJIT_MEM1(SLJIT_R0), IC_FIELD(guard0)), pc);
}

/* R2 = &storage(R1)->values[cache(R0)->index0] - offsetof(values). */
static void emit_shape_slot_address(struct sljit_compiler* c) {
    sljit_emit_op1(c, SLJIT_MOV_U32, SLJIT_R2, 0, SLJIT_MEM1(SLJIT_R0), IC_FIELD(index0));
    emit_value_index(c, SLJIT_R2, SLJIT_R1, 0, SLJIT_R2, 0);
}

static void emit_helper_call(TinyJitEmitter* out, int pc);

/* Descriptors execute Python through the shared, guarded IC, then resume native
 * code. Select this at compilation so ordinary shape loads/stores pay no extra
 * run-time branch. The helper also handles later cache/type changes. */
static bool descriptor_attr_site(const RegCode* code, int pc, bool store) {
    const uint16_t index = site_cache_index(code, pc);
    if(index == REG_IC_NONE || index >= (uint32_t)code->inline_caches.length) return false;
    const RegInlineCache* cache = c11__at(RegInlineCache, &code->inline_caches, index);
    if(store)
        return cache->kind == REG_IC_KIND_STORE_ATTR && cache->variant == REG_STORE_ATTR_CACHE_DESCRIPTOR;
    return cache->kind == REG_IC_KIND_ATTR &&
           (cache->variant == REG_ATTR_CACHE_DATA_DESCRIPTOR || cache->variant == REG_ATTR_CACHE_DESCRIPTOR);
}

static bool inline_shape_slot_valid(py_Type type, uintptr_t shape, py_Name name, int slot);

/* Inline the common forwarding descriptor: return obj._field / obj._field =
 * value. All guards precede the read/write; any mismatch invokes the original
 * descriptor. No descriptor body or instance value is cached as a result. */
static bool emit_descriptor_field(TinyJitEmitter* out, RegBytecode inst, int pc, bool store) {
    const RegInlineCache* outer = c11__at(RegInlineCache, &out->code->inline_caches,
                                         site_cache_index(out->code, pc));
    const uint64_t version = tinypy_current_vm->type_version;
    if(outer->version0 != version) return false;
    py_Ref method = (py_Ref)outer->guard1;
    if(method == NULL || method->type != tp_function) return false;
    Function* fn = py_touserdata(method);
    const FuncDecl* decl = fn->decl;
    if(fn->cfunc != NULL || decl == NULL || decl->type != FuncType_SIMPLE ||
       decl->args.length != 3 || decl->regcode_state != REGCODE_READY) return false;
    const RegCode* rc = decl->regcode;
    const RegBytecode* words = rc->code.data;
    int start = 0, field_pc;
    if(!store && rc->code.length == 7) {
        /* if obj is None: return self; return obj._field */
        if(outer->type == tp_NoneType || RBC_OP(words[0]) != RBC_LOAD_NONE ||
           RBC_OP(words[1]) != RBC_IS || RBC_B(words[1]) != 1 ||
           RBC_C(words[1]) != RBC_A(words[0]) ||
           RBC_OP(words[2]) != RBC_JUMP_IF_FALSE || RBC_A(words[2]) != RBC_A(words[1]) ||
           RBC_SBX(words[2]) != 2 || RBC_OP(words[3]) != RBC_RETURN || RBC_A(words[3]) != 0)
            return false;
        start = 4;
    }
    if(store) {
        if(rc->code.length != 4 || RBC_OP(words[0]) != RBC_MOVE || RBC_B(words[0]) != 2 ||
           RBC_OP(words[1]) != RBC_MOVE || RBC_B(words[1]) != 1 ||
           RBC_A(words[1]) != RBC_A(words[0]) + 1u ||
           (RBC_OP(words[2]) != RBC_STORE_ATTR && RBC_OP(words[2]) != RBC_STORE_ATTR_IC) ||
           RBC_A(words[2]) != RBC_A(words[0]) || RBC_OP(words[3]) != RBC_RETURN_NONE)
            return false;
        field_pc = 2;
    } else {
        if(rc->code.length != start + 3 || RBC_OP(words[start]) != RBC_MOVE || RBC_B(words[start]) != 1 ||
           (RBC_OP(words[start + 1]) != RBC_LOAD_ATTR && RBC_OP(words[start + 1]) != RBC_LOAD_ATTR_IC) ||
           RBC_A(words[start + 1]) != RBC_A(words[start]) ||
           RBC_OP(words[start + 2]) != RBC_RETURN || RBC_A(words[start + 2]) != RBC_A(words[start]))
            return false;
        field_pc = start + 1;
    }
    const uint16_t index = site_cache_index(rc, field_pc);
    if(index == REG_IC_NONE || index >= (uint32_t)rc->inline_caches.length) return false;
    const RegInlineCache* field = c11__at(RegInlineCache, &rc->inline_caches, index);
    if(field->kind != (store ? REG_IC_KIND_STORE_ATTR : REG_IC_KIND_ATTR) ||
       field->variant != (store ? REG_STORE_ATTR_CACHE_SLOT : REG_ATTR_CACHE_SHAPE_SLOT) ||
       field->version0 != version || field->type != outer->type ||
       RBC_BX(words[field_pc]) >= decl->code.names.length) return false;
    const py_Name name = c11__getitem(py_Name, &decl->code.names, RBC_BX(words[field_pc]));
    if(!inline_shape_slot_valid(field->type, field->guard0, name, (int)field->index0) ||
       (store && tinypy_typeinfo(field->type)->setattribute != NULL)) return false;
    if(!store && outer->variant == REG_ATTR_CACHE_DESCRIPTOR) {
        const py_Name public_name = c11__getitem(py_Name, &out->target->source->names, RBC_BX(inst));
        if(Shape__lookup((const Shape*)field->guard0, public_name) >= 0) return false;
    }

    struct sljit_compiler* c = out->compiler;
    const unsigned a = RBC_A(inst), object = a + (store ? 1u : 0u);
    ic_miss(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_MEM1(SLJIT_S1), RUN_FIELD(type_version),
                              SLJIT_IMM, (sljit_sw)version), pc);
    sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0), field_offset(object, offsetof(py_TValue, type)));
    ic_miss(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, field->type), pc);
    /* Preserve call safepoints, tracing, watchdogs and recursion/stack limits. */
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S1), RUN_FIELD(vm));
    ic_miss(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_MEM1(SLJIT_R0), offsetof(VM, trace_info.func), SLJIT_IMM, 0), pc);
#if TINYPY_ENABLE_WATCHDOG
    ic_miss(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_MEM1(SLJIT_R0), offsetof(VM, watchdog_info.max_reset_time),
                              SLJIT_IMM, 0), pc);
#endif
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0), offsetof(VM, heap.gc_counter));
    ic_miss(out, sljit_emit_cmp(c, SLJIT_GREATER_EQUAL, SLJIT_R1, 0,
                              SLJIT_MEM1(SLJIT_R0), offsetof(VM, heap.gc_threshold)), pc);
    sljit_emit_op1(c, SLJIT_MOV_S32, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0), offsetof(VM, recursion_depth));
    sljit_emit_op2(c, SLJIT_ADD, SLJIT_R1, 0, SLJIT_R1, 0, SLJIT_IMM, 1);
    sljit_emit_op1(c, SLJIT_MOV_S32, SLJIT_R2, 0, SLJIT_MEM1(SLJIT_R0), offsetof(VM, max_recursion_depth));
    ic_miss(out, sljit_emit_cmp(c, SLJIT_SIG_GREATER_EQUAL, SLJIT_R1, 0, SLJIT_R2, 0), pc);
    sljit_emit_op2(c, SLJIT_ADD, SLJIT_R1, 0, SLJIT_S0, 0, SLJIT_IMM,
                   (out->code->nregs + 2u + rc->nregs) * sizeof(py_TValue));
    ic_miss(out, sljit_emit_cmp(c, SLJIT_GREATER, SLJIT_R1, 0,
                              SLJIT_MEM1(SLJIT_R0), offsetof(VM, stack.end)), pc);
    sljit_emit_op1(c, SLJIT_MOV_U8, SLJIT_R2, 0, SLJIT_MEM1(SLJIT_S0), field_offset(object, offsetof(py_TValue, is_ptr)));
    ic_miss(out, sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R2, 0, SLJIT_IMM, 0), pc);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R2, 0, SLJIT_MEM1(SLJIT_S0), field_offset(object, offsetof(py_TValue, _obj)));
    sljit_emit_op1(c, SLJIT_MOV_S32, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R2), offsetof(PyObject, slots));
    ic_miss(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R1, 0, SLJIT_IMM, TINYPY_OBJ_SHAPED_SLOTS), pc);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R2), offsetof(PyObject, flex));
    ic_miss(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_MEM1(SLJIT_R1), offsetof(ShapeStorage, shape),
                              SLJIT_IMM, (sljit_sw)field->guard0), pc);
    const sljit_sw offset = offsetof(ShapeStorage, values) + field->index0 * sizeof(py_TValue);
    if(store) {
        emit_write_barrier_for(c, SLJIT_R2, SLJIT_R0, a);
        emit_store_value(c, SLJIT_R1, offset, a);
    } else {
        sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_R1), offset + offsetof(py_TValue, type));
        ic_miss(out, sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, tp_nil), pc);
        emit_load_value(c, a, SLJIT_R1, offset);
    }
    jit_trace(NULL, "inlined descriptor %s at pc=%d", store ? "setter" : "getter", pc);
    return true;
}

/* LOAD_ATTR[_IC] A, Bx (in place): instance slot or cached descriptor call. */
static void emit_load_attr(TinyJitEmitter* out, RegBytecode inst, int pc) {
    if(descriptor_attr_site(out->code, pc, false)) {
        if(!emit_descriptor_field(out, inst, pc, false)) emit_helper_call(out, pc);
        return;
    }
    struct sljit_compiler* c = out->compiler;
    const unsigned a = RBC_A(inst);
    const sljit_sw values = (sljit_sw)offsetof(ShapeStorage, values);
    emit_cache_entry(out, pc, REG_IC_KIND_ATTR);
    emit_require_variant(out, pc, REG_ATTR_CACHE_SHAPE_SLOT);
    emit_shape_guard(out, pc, a);
    emit_shape_slot_address(c);
    /* A deleted attribute leaves a nil slot: the interpreter raises/falls back. */
    sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_R2),
                   values + (sljit_sw)offsetof(py_TValue, type));
    ic_miss(out, sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, tp_nil), pc);
    emit_load_value(c, a, SLJIT_R2, values);
}

/* STORE_ATTR[_IC] A, Bx: R[A + 1].name = R[A]; mirrors reg_store_attr_cache_apply(). */
static void emit_store_attr(TinyJitEmitter* out, RegBytecode inst, int pc) {
    if(descriptor_attr_site(out->code, pc, true)) {
        if(!emit_descriptor_field(out, inst, pc, true)) emit_helper_call(out, pc);
        return;
    }
    struct sljit_compiler* c = out->compiler;
    const unsigned a = RBC_A(inst);
    emit_cache_entry(out, pc, REG_IC_KIND_STORE_ATTR);
    emit_shape_guard(out, pc, a + 1);
    /* R0 = cache, R1 = storage: log the instance (R2) before writing it. */
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R2, 0, SLJIT_MEM1(SLJIT_S0), field_offset(a + 1, offsetof(py_TValue, _obj)));
    emit_write_barrier_for(c, SLJIT_R2, SLJIT_R3, a);
    sljit_emit_op1(c, SLJIT_MOV_U8, SLJIT_R2, 0, SLJIT_MEM1(SLJIT_R0), IC_FIELD(variant));
    struct sljit_jump* plain = sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R2, 0,
                                              SLJIT_IMM, REG_STORE_ATTR_CACHE_SLOT);
    ic_miss(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R2, 0,
                                 SLJIT_IMM, REG_STORE_ATTR_CACHE_TRANSITION), pc);
    /* Transition: only while the storage has room (growth reallocates). */
    sljit_emit_op1(c, SLJIT_MOV_U16, SLJIT_R2, 0, SLJIT_MEM1(SLJIT_R1),
                   (sljit_sw)offsetof(ShapeStorage, capacity));
    ic_miss(out, sljit_emit_cmp(c, SLJIT_LESS_EQUAL | SLJIT_32, SLJIT_R2, 0,
                                 SLJIT_MEM1(SLJIT_R0), IC_FIELD(index0)), pc);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R2, 0, SLJIT_MEM1(SLJIT_R0), IC_FIELD(guard1));
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_MEM1(SLJIT_R1), (sljit_sw)offsetof(ShapeStorage, shape),
                   SLJIT_R2, 0);
    struct sljit_label* store = sljit_emit_label(c);
    if(plain == NULL || store == NULL) {
        out->failed = true;
        return;
    }
    sljit_set_label(plain, store);
    emit_shape_slot_address(c);
    emit_store_value(c, SLJIT_R2, (sljit_sw)offsetof(ShapeStorage, values), a);
}

/*
 * LOAD_METHOD[_IC] A, Bx: R[A + 1] = R[A]; R[A] = *cache->slot. Mirrors the
 * REG_METHOD_CACHE_BIND_SELF variant of reg_method_cache_apply(): the fill
 * already rejected getunboundmethod hooks and super (both guarded by
 * type_version). An instance must not shadow the method: objects without a
 * namespace never do, a shaped object only at the shape verified in guard0;
 * everything else takes the slow path.
 */
static void emit_load_method(TinyJitEmitter* out, RegBytecode inst, int pc) {
    struct sljit_compiler* c = out->compiler;
    const unsigned a = RBC_A(inst);
    emit_cache_entry(out, pc, REG_IC_KIND_METHOD);
    emit_require_variant(out, pc, REG_METHOD_CACHE_BIND_SELF);
    sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_S0),
                   field_offset(a, offsetof(py_TValue, type)));
    sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R2, 0, SLJIT_MEM1(SLJIT_R0), IC_FIELD(type));
    ic_miss(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R1, 0, SLJIT_R2, 0), pc);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_S1), RUN_FIELD(type_version));
    ic_miss(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R1, 0,
                                SLJIT_MEM1(SLJIT_R0), IC_FIELD(version0)), pc);

    sljit_emit_op1(c, SLJIT_MOV_U8, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_S0),
                   field_offset(a, offsetof(py_TValue, is_ptr)));
    struct sljit_jump* scalar = sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R1, 0, SLJIT_IMM, 0);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_S0),
                   field_offset(a, offsetof(py_TValue, _obj)));
    sljit_emit_op1(c, SLJIT_MOV_S32, SLJIT_R2, 0, SLJIT_MEM1(SLJIT_R1),
                   (sljit_sw)offsetof(PyObject, slots));
    struct sljit_jump* no_namespace = sljit_emit_cmp(c, SLJIT_SIG_GREATER_EQUAL,
                                                     SLJIT_R2, 0, SLJIT_IMM, 0);
    ic_miss(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R2, 0,
                                SLJIT_IMM, TINYPY_OBJ_SHAPED_SLOTS), pc);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R1),
                   (sljit_sw)offsetof(PyObject, flex));
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R2, 0, SLJIT_MEM1(SLJIT_R1),
                   (sljit_sw)offsetof(ShapeStorage, shape));
    ic_miss(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R2, 0,
                                SLJIT_MEM1(SLJIT_R0), IC_FIELD(guard0)), pc);
    struct sljit_label* bind = sljit_emit_label(c);
    if(scalar == NULL || no_namespace == NULL || bind == NULL) {
        out->failed = true;
        return;
    }
    sljit_set_label(scalar, bind);
    sljit_set_label(no_namespace, bind);

    /* self first (R0 still holds the cache), then the cached function. */
    for(size_t i = 0; i < sizeof(py_TValue); i += sizeof(uint64_t)) {
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_S0), field_offset(a, i));
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_MEM1(SLJIT_S0), field_offset(a + 1, i), SLJIT_R1, 0);
    }
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R2, 0, SLJIT_MEM1(SLJIT_R0), IC_FIELD(slot));
    emit_load_value(c, a, SLJIT_R2, 0);
}

/* ------------------------------------------------------------------------ */
/* Helper calls                                                              */
/* ------------------------------------------------------------------------ */

/*
 * Runs the instruction at `pc` through the interpreter's implementation. The
 * callee may have added inline caches (moving the array) or changed types, so
 * the per-entry state is refreshed before native code continues.
 */
#define TINYJIT_REPROFILE_STEPS 4096u

/* Helpers whose site the type profile could turn native: arithmetic,
 * comparisons and subscripts. Calls, iterators and builders never change. */
static bool type_dependent_helper(RegOpcode op) {
    return is_island_op(op) || op == RBC_POW || op == RBC_LOAD_SUBSCR || op == RBC_LOAD_SUBSCR_OP ||
           op == RBC_LOAD_SUBSCR_BRANCH || op == RBC_STORE_SUBSCR || op == RBC_UNPACK_SEQUENCE ||
           op == RBC_FOR_UNPACK;
}

/* Sites the current profile types: numeric islands, exact-container
 * subscripts, unpacks and destructuring loops; plus the subscript, unpack
 * and FOR_UNPACK sites that have a profile at all, since one turns their
 * helper call into native code (classify_site). Recompiling pays only when
 * this grew since compilation. */
static uint32_t typed_site_count(const RegCode* code) {
    uint32_t count = 0;
    for(int pc = 0; pc < code->code.length; pc++) {
        const RegOpcode op = RBC_OP(c11__getitem(RegBytecode, &code->code, pc));
        if(is_island_op(op) || op == RBC_POW) {
            const TinyJitSiteKind kind = classify_site(code, pc, op);
            count += kind == TINYJIT_SITE_ISLAND || kind == TINYJIT_SITE_FLOAT_ISLAND;
        } else if(op == RBC_LOAD_SUBSCR || op == RBC_LOAD_SUBSCR_OP || op == RBC_LOAD_SUBSCR_BRANCH ||
                  op == RBC_STORE_SUBSCR) {
            count += (RegProfile__site(code, pc) != NULL) + (region_item_type(code, pc) != 0);
        } else if(op == RBC_UNPACK_SEQUENCE) {
            uint32_t imm;
            count += (RegProfile__site(code, pc) != NULL) + profile_unpack_imm(code, pc, &imm);
        } else if(op == RBC_FOR_UNPACK) {
            count += (RegProfile__site(code, pc) != NULL) + profile_list_iterator(code, pc, NULL);
        }
    }
    return count;
}

/* After a helper ran the instruction at `pc`: the caches and type version it
 * may have changed, and the count of type-dependent steps that asks for one
 * recompile with the profile they recorded (reprofile_code). */
static void helper_step_done(TinyJitRun* run, sljit_sw pc) {
    run->caches = (RegInlineCache*)run->code->inline_caches.data;
    run->type_version = run->vm->type_version;
    run->helper_calls++;
    TinyJitCode* compiled = (TinyJitCode*)run->compiled;
    if(compiled != NULL && !compiled->reprofiled &&
       type_dependent_helper(RBC_OP(c11__getitem(RegBytecode, &run->code->code, pc))) &&
       ++compiled->helper_steps == TINYJIT_REPROFILE_STEPS)
        compiled->reprofile_due = 1;
}

static sljit_sw SLJIT_FUNC tinyjit_helper_step(TinyJitRun* run, sljit_sw pc, RegJitStepFn step) {
    const bool ok = step(run->vm, run->frame, run->code, (int32_t)pc);
    helper_step_done(run, pc);
    return ok;
}

static bool native_enter_at(VM* vm, py_Frame* frame, RegCode* code,
                            int32_t start_pc, RegJitExit* exit, void* userdata);
static bool native_construct(VM* vm, py_Type type, int argc, py_Ref argv);

/* Every read and arithmetic operation is retained, including dead results:
 * guard failure retries the original body before any observable effect. */
static TinyFactoryPlan* analyze_factory(const FuncDecl* decl, const RegCode* code) {
    enum { F_UNKNOWN, F_ARGUMENT, F_GLOBAL, F_NIL, F_FIELD, F_NUMBER };
    typedef struct { unsigned kind, index; } Value;
    if(decl->type != FuncType_SIMPLE || decl->args.length != 2 ||
       code->nregs > 64 || code->code.length > 64) return NULL;
    Value values[64] = {{0}};
    values[0] = (Value){F_ARGUMENT, 0};
    values[1] = (Value){F_ARGUMENT, 1};
    TinyFactoryPlan plan = {0};
    plan.version = tinypy_current_vm->type_version;
    for(int pc = 0; pc < code->code.length; pc++) {
        RegBytecode inst = c11__getitem(RegBytecode, &code->code, pc);
        RegOpcode op = RBC_OP(inst);
        unsigned a = RBC_A(inst), b = RBC_B(inst), c = RBC_C(inst);
        if(a >= code->nregs) return NULL;
        switch(op) {
            case RBC_NOP: break;
            case RBC_MOVE:
                if(b >= code->nregs) return NULL;
                values[a] = values[b];
                break;
            case RBC_CHECK_BOUND:
                if(values[a].kind == F_UNKNOWN) return NULL;
                break;
            case RBC_LOAD_GLOBAL: case RBC_LOAD_GLOBAL_IC: case RBC_LOAD_GLOBAL_CALL_IC:
            case RBC_LOAD_NONLOCAL: case RBC_LOAD_NONLOCAL_IC: case RBC_LOAD_NONLOCAL_CALL_IC:
                if(RBC_BX(inst) >= decl->code.names.length) return NULL;
                /* Only the constructor binding may be read globally. */
                if(plan.global != NULL) return NULL;
                plan.global = c11__getitem(py_Name, &decl->code.names, RBC_BX(inst));
                values[a] = (Value){F_GLOBAL, 0};
                break;
            case RBC_LOAD_NIL: values[a] = (Value){F_NIL, 0}; break;
            case RBC_LOAD_ATTR: case RBC_LOAD_ATTR_IC: case RBC_LOAD_ATTR_OP_IC: case RBC_LOAD_ATTR_BRANCH_IC: {
                const RegInlineCache* cache = RegProfile__inline_cache(code, pc);
                if(values[a].kind != F_ARGUMENT || plan.field_count == TINYJIT_FACTORY_FIELDS ||
                   cache == NULL || cache->kind != REG_IC_KIND_ATTR ||
                   cache->variant != REG_ATTR_CACHE_SHAPE_SLOT ||
                   cache->version0 != plan.version || cache->guard0 == 0 ||
                   cache->index0 > UINT16_MAX || RBC_BX(inst) >= decl->code.names.length)
                    return NULL;
                plan.fields[plan.field_count] = (TinyFactoryField){
                    (Shape*)cache->guard0,
                    c11__getitem(py_Name, &decl->code.names, RBC_BX(inst)),
                    cache->type, (uint16_t)cache->index0,
                    (uint8_t)values[a].index};
                values[a] = (Value){F_FIELD, plan.field_count++};
                break;
            }
            case RBC_ADD: case RBC_ADD_INT: case RBC_ADD_NUM:
            case RBC_SUB: case RBC_SUB_INT: case RBC_SUB_NUM:
                if(b >= code->nregs || c >= code->nregs || values[b].kind != F_FIELD ||
                   values[c].kind != F_FIELD || plan.op_count == TINYJIT_FACTORY_OPS) return NULL;
                plan.ops[plan.op_count] = (TinyFactoryOp){(uint8_t)values[b].index,
                    (uint8_t)values[c].index,
                    op == RBC_SUB || op == RBC_SUB_INT || op == RBC_SUB_NUM};
                values[a] = (Value){F_NUMBER, plan.op_count++};
                break;
            case RBC_CALL: case RBC_CALL_IC: {
                if(c != 0 || b == 0 || b > JIT_EA_MAX_COMPONENTS || a + b + 1 >= code->nregs ||
                   values[a].kind != F_GLOBAL || values[a + 1].kind != F_NIL ||
                   pc + 2 != code->code.length) return NULL;
                RegBytecode ret = c11__getitem(RegBytecode, &code->code, pc + 1);
                if(RBC_OP(ret) != RBC_RETURN || RBC_A(ret) != a) return NULL;
                const RegInlineCache* cache = RegProfile__inline_cache(code, pc);
                if(cache == NULL || cache->kind != REG_IC_KIND_CALL ||
                   cache->variant != REG_CALL_CACHE_CONSTRUCT || cache->argc != b) return NULL;
                plan.type = cache->type;
                plan.argc = (uint8_t)b;
                for(unsigned i = 0; i < b; i++) {
                    if(values[a + 2 + i].kind != F_NUMBER) return NULL;
                    plan.outputs[i] = (uint8_t)values[a + 2 + i].index;
                }
                TinyFactoryPlan* result = malloc(sizeof(*result));
                if(result != NULL) *result = plan;
                return result;
            }
            default: return NULL;
        }
    }
    return NULL;
}

/* No borrowed function/code pointer survives a call or a type mutation. */
static Function* factory_operator(py_Type type, RegOpcode op) {
    /* A real-valued path can quicken this PC after the caller was compiled. */
    py_Name name;
    switch(op) {
        case RBC_ADD: case RBC_ADD_INT: case RBC_ADD_NUM: name = __add__; break;
        case RBC_SUB: case RBC_SUB_INT: case RBC_SUB_NUM: name = __sub__; break;
        default: return NULL;
    }
    py_Name inplace = RegVM__inplace_name(op);
    if(inplace && py_tpfindmagic(type, inplace)) return NULL;
    py_Ref method = tinypy_tpfindmagic(tinypy_typeinfo(type), name);
    if(method == NULL || method->type != tp_function) return NULL;
    Function* fn = py_touserdata(method);
    RegCode* code = fn->decl->regcode;
    if(fn->cfunc != NULL || fn->decl->type != FuncType_SIMPLE || fn->decl->args.length != 2 ||
       fn->decl->regcode_state != REGCODE_READY || code == NULL ||
       code->function_jit_state != REG_JIT_COMPILED || code->jit_code == NULL ||
       ((TinyJitCode*)code->jit_code)->factory == NULL) return NULL;
    return fn;
}

static int factory_virtual_field(const JitEaVirtual* v, const TinyFactoryField* field) {
    if(v->type != field->type) return -1;
    if(field->slot < v->field_count && v->fields[field->slot].name == field->name)
        return field->slot;
    for(int i = 0; i < v->field_count; i++)
        if(v->fields[i].name == field->name) return i;
    return -1;
}

static bool factory_accepts_virtual(const RegCode* code, int pc,
                                     const JitEaVirtual* v, unsigned mask) {
    const RegProfileSite* site = RegProfile__site(code, pc);
    uint32_t pair = 0;
    if(site == NULL || RegProfile__type_pair_confidence_16(&site->types, &pair) < 0xC000u)
        return false;
    py_Type lhs = (mask & 1) ? v->type : (py_Type)(pair & 0xFFFFu);
    Function* fn = factory_operator(lhs, RBC_OP(c11__getitem(RegBytecode, &code->code, pc)));
    if(fn == NULL) return false;
    const TinyFactoryPlan* plan = ((TinyJitCode*)fn->decl->regcode->jit_code)->factory;
    if(plan->version != tinypy_current_vm->type_version) return false;
    for(unsigned i = 0; i < plan->field_count; i++) {
        const TinyFactoryField* field = &plan->fields[i];
        if((mask & (1u << field->argument)) && factory_virtual_field(v, field) < 0) return false;
    }
    return true;
}

static bool try_factory(VM* vm, Function* fn, const TinyFactoryPlan* plan, py_Ref args,
                        const JitEaVirtual* v, const py_TValue* save, unsigned virtual_mask) {
    if(plan == NULL || plan->version != vm->type_version || fn->closure != NULL ||
       fn->globals.type != tp_module || vm->recursion_depth + 2 >= vm->max_recursion_depth)
        return false;
    py_Ref binding = NameDict__try_get(PyObject__dict(fn->globals._obj), plan->global);
    if(binding == NULL || binding->type != tp_type || py_totype(binding) != plan->type) return false;
    py_TypeInfo* ti = tinypy_typeinfo(plan->type);
    if(ti->magics_version != vm->type_version) tinypy_tpresolvemagics(ti);
    if(ti->cached_init.type != tp_function) return false;
    Function* init = py_touserdata(&ti->cached_init);
    RegCode* init_code = init->decl->regcode;
    /* A fused operator also skips py_binaryop's two rooted operand slots. */
    if(init_code == NULL || (size_t)(vm->stack.end - vm->stack.sp) <
       (size_t)fn->decl->regcode->nregs + (size_t)init_code->nregs +
       (virtual_mask ? 6u : 4u)) return false;
    py_TValue fields[TINYJIT_FACTORY_FIELDS], numbers[TINYJIT_FACTORY_OPS];
    py_TValue output[JIT_EA_MAX_COMPONENTS];
    for(unsigned i = 0; i < plan->field_count; i++) {
        const TinyFactoryField* field = &plan->fields[i];
        if(virtual_mask & (1u << field->argument)) {
            int slot = factory_virtual_field(v, field);
            if(slot < 0) return false;
            fields[i] = save[slot];
        } else {
            py_Ref arg = args + field->argument;
            if(arg->type != field->type || !arg->is_ptr || arg->_obj->slots != TINYPY_OBJ_SHAPED_SLOTS)
                return false;
            ShapeStorage* storage = *(ShapeStorage**)arg->_obj->flex;
            if(storage == NULL || storage->shape != field->shape ||
               field->slot >= ShapeStorage__slot_count(storage)) return false;
            fields[i] = storage->values[field->slot];
        }
        if(fields[i].type != tp_int && fields[i].type != tp_float) return false;
    }
    for(unsigned i = 0; i < plan->op_count; i++) {
        const TinyFactoryOp* op = &plan->ops[i];
        py_Ref a = &fields[op->lhs], b = &fields[op->rhs];
        if(a->type == tp_int && b->type == tp_int) {
            /* Unsigned arithmetic avoids signed-overflow UB on every compiler. */
            uint64_t x = (uint64_t)a->_i64, y = (uint64_t)b->_i64;
            uint64_t result = op->subtract ? x - y : x + y;
            uint64_t signs = op->subtract ? x ^ y : ~(x ^ y);
            if((signs & (x ^ result)) >> 63) return false;
            int64_t value;
            memcpy(&value, &result, sizeof(value));
            py_newint(&numbers[i], value);
        } else {
            double x = a->type == tp_int ? (double)a->_i64 : a->_f64;
            double y = b->type == tp_int ? (double)b->_i64 : b->_f64;
            py_newfloat(&numbers[i], op->subtract ? x - y : x + y);
        }
    }
    for(unsigned i = 0; i < plan->argc; i++) output[i] = numbers[plan->outputs[i]];
    /* No calls or allocation have occurred. The existing constructor guard
     * validates __new__, __init__, descriptors and hooks before allocating a
     * real, independent object. Allocation here cannot trigger a collection. */
    if(!native_construct(vm, plan->type, plan->argc, output)) return false;
    /* Match a completed call: inspection must not expose the caller as the
     * most recently invoked function merely because its callee was fused. */
    vm->curr_function = vm->stack.sp;
    ((TinyJitContext*)vm->regjit_userdata)->factory_returns++;
    return true;
}

/* Shared direct entry for JIT calls and C-side py_call (including operators).
 * Skip vectorcall/RegVM dispatch setup; retain a complete rooted Python frame
 * for arbitrary bodies, exceptions and deopts. Pure numeric factories can
 * finish before creating that frame because their guarded prefix has no effects. */
static TINYPY_INLINE int native_call(VM* vm, py_Ref callable, int argc, py_Ref args) {
    /* py_call may receive C locals: let its normal path root them before a GC
     * safepoint. Declining here must neither allocate nor execute Python. */
    if(callable->type != tp_function || argc < 0 || vm->trace_info.func != NULL ||
       (vm->heap.gc_enabled && vm->heap.gc_counter >= vm->heap.gc_threshold)
#if TINYPY_ENABLE_WATCHDOG
       || vm->watchdog_info.max_reset_time > 0
#endif
       ) return -1;
    Function* fn = py_touserdata(callable);
    FuncDecl* decl = fn->decl;
    RegCode* code = decl->regcode;
    if(fn->cfunc != NULL || decl->type != FuncType_SIMPLE || Memo__guards_calls(decl) ||
       decl->regcode_state != REGCODE_READY || code == NULL ||
       code->function_jit_state != REG_JIT_COMPILED || code->jit_code == NULL ||
       argc != decl->args.length ||
       ((TinyJitCode*)code->jit_code)->valid_entry_pc[0] == 0 ||
       ((TinyJitCode*)code->jit_code)->reprofile_due || /* the interpreter's entry recompiles first */
       vm->recursion_depth + 1 >= vm->max_recursion_depth)
        return -1;
    py_TValue* p0 = vm->stack.sp;
    if((size_t)(vm->stack.end - p0) < (size_t)code->nregs + 2) return -1;
    const TinyFactoryPlan* factory = ((TinyJitCode*)code->jit_code)->factory;
    if(factory != NULL && try_factory(vm, fn, factory, args, NULL, NULL, 0)) return 1;
    py_TValue* argv = p0 + 2;
    const py_TValue function = *callable;
    if(argc != 0) memmove(argv, args, (size_t)argc * sizeof(py_TValue));
    p0[0] = function;
    py_newnil(p0 + 1);
    memset(argv + argc, 0, (size_t)(code->nregs - argc) * sizeof(py_TValue));
    vm->curr_function = p0;
    vm->stack.sp = argv + code->nregs;
    py_Frame frame;
    frame.f_back = vm->top_frame;
    frame.co = &decl->code;
    frame.p0 = p0;
    frame.module = fn->module;
    frame.globals = &fn->globals;
    frame.locals = argv;
    frame.is_locals_special = false;
    frame.ip = c11__getitem(int32_t, &code->source_ip, 0);
    frame.storage_kind = FRAME_STORAGE_NATIVE;
    c11_vector__ctor(&frame.exc_stack, sizeof(FrameExcInfo));
    vm->top_frame = &frame;
    vm->recursion_depth++;
    RegJitExit exit = {0};
    bool entered = native_enter_at(vm, &frame, code, 0, &exit, vm->regjit_userdata);
    FrameResult result;
    if(entered && exit.kind == REG_JIT_EXIT_RETURN) {
        /* No exception handler opcode is native: this vector is still empty. */
        c11__rtassert(frame.exc_stack.data == NULL);
        if(vm->trace_info.func != NULL) VM__pop_frame(vm);
        else {
            vm->top_frame = frame.f_back;
            vm->recursion_depth--;
        }
        result = RES_RETURN;
    } else if(entered && exit.kind == REG_JIT_EXIT_ERROR) {
        result = RegVM__slow_error(vm, &frame, frame.ip);
    } else {
        c11__rtassert(!entered || exit.kind == REG_JIT_EXIT_RESUME);
        result = RegVM__resume_frame(vm, code, entered ? exit.resume_pc : 0);
    }
    vm->stack.sp = p0;
    return result == RES_RETURN;
}

static sljit_sw SLJIT_FUNC tinyjit_call(TinyJitRun* run, sljit_sw pc, RegJitStepFn step) {
    VM* vm = run->vm;
    run->frame->ip = c11__getitem(int32_t, &run->code->source_ip, pc);
    /* A collection can change class/callable bindings through Python callbacks. */
    if(vm->heap.gc_enabled && vm->heap.gc_counter >= vm->heap.gc_threshold)
        ManagedHeap__collect_hint(&vm->heap);
    const RegBytecode inst = c11__getitem(RegBytecode, &run->code->code, pc);
    py_TValue* callbase = run->frame->locals + RBC_A(inst);
    if(RBC_C(inst) != 0) return tinyjit_helper_step(run, pc, step);
    int result = -1;
    if(callbase->type == tp_function) {
        const bool bound = !py_isnil(callbase + 1);
        result = native_call(vm, callbase, RBC_B(inst) + bound, callbase + (bound ? 1 : 2));
    } else if(callbase->type == tp_type && py_isnil(callbase + 1) &&
              native_construct(vm, py_totype(callbase), RBC_B(inst), callbase + 2)) {
        result = 1;
    }
    if(result < 0) return tinyjit_helper_step(run, pc, step);
    /* A callee may become native before this site's interpreter cache warmed.
     * Keep successful calls visible to subsequent compilations of the caller;
     * otherwise cold calls inside early-compiled loops never become inlinable. */
    if(result && RBC_OP(inst) == RBC_CALL) RegVM__jit_cache_call(run->code, (int32_t)pc, callbase);
    if(result) *callbase = vm->last_retval;
    run->caches = (RegInlineCache*)run->code->inline_caches.data;
    run->type_version = vm->type_version;
    run->helper_calls++;
    return result;
}

/*
 * A callee whose body only returns a constant (`pass`, `return None`,
 * `return 3`, ...) cannot raise, call out or observe its frame, so calling it
 * is equivalent to producing that constant.
 */
static bool trivial_callee_result(FuncDecl* decl, py_TValue* out) {
    RegCode* rc = RegVM__ensure_code(decl);
    if(rc == NULL) return false;
    const RegBytecode* words = (const RegBytecode*)rc->code.data;
    const int n = rc->code.length;
    int i = 0;
    while(i < n && RBC_OP(words[i]) == RBC_NOP) i++;
    if(i >= n) return false;
    const RegBytecode first = words[i];
    if(RBC_OP(first) == RBC_RETURN_NONE) {
        py_newnone(out);
        return true;
    }
    if(i + 1 >= n || RBC_OP(words[i + 1]) != RBC_RETURN || RBC_A(words[i + 1]) != RBC_A(first))
        return false;
    switch(RBC_OP(first)) {
        case RBC_LOAD_NONE: py_newnone(out); return true;
        case RBC_LOAD_BOOL: py_newbool(out, RBC_B(first) != 0); return true;
        case RBC_LOAD_I16: py_newint(out, RBC_SBX(first)); return true;
        case RBC_LOAD_CONST:
            if(RBC_BX(first) >= decl->code.consts.length) return false;
            *out = c11__getitem(py_TValue, &decl->code.consts, RBC_BX(first));
            return true;
        default: return false;
    }
}

static void emit_helper_call(TinyJitEmitter* out, int pc);
static bool emit_identity(struct sljit_compiler* c, sljit_s32 lm, sljit_sw lw, sljit_s32 rm, sljit_sw rw,
                          TinyJumpList* slow);

/*
 * Inlining of small Python callees, bound methods included.
 *
 * The callee's bytecode is expanded symbolically along every forward path,
 * each with its own environment. One walker runs twice: a dry run validates
 * the whole body and sizes its scratch area, then the same walk emits code, so
 * an unsupported instruction never leaves a partial body in the compiler.
 *
 * Unboxed values live in scratch registers (R2-R7, FR2-FR5) or, beyond those,
 * in a native-frame scratch area. Boxed values are either the caller's
 * argument registers or py_TValue copies in that area (field, list and global
 * reads). Every speculation (types, shapes, overflow, bounds, ...) jumps to
 * the original call, which then executes the callee from its start. Heap
 * writes (list items, instance attributes) are checked where they occur but
 * performed only when the body returns, so a failure anywhere still runs the
 * original call without repeating an effect; later reads of a written
 * location see the pending value, and reads that might alias one reject the
 * callee. An inlined body never allocates, calls out or reaches a GC
 * safepoint, so raw object pointers and field copies stay valid until it
 * returns.
 *
 * Calls inside the body (methods resolved through the class, functions of the
 * same module) are inlined in turn, up to TINYJIT_INLINE_FRAMES levels. A
 * `while` loop keeps the registers it writes in fixed locations: the backedge
 * checks that each keeps its representation and moves the new values there.
 * Loops may not write the heap, and a loop running longer than
 * TINYJIT_INLINE_LOOP_ITERATIONS falls back to the original call.
 */
#define TINYJIT_INLINE_CODE 128
#define TINYJIT_INLINE_REGS 64
#define TINYJIT_INLINE_IDS 192
#define TINYJIT_INLINE_DEPTH 6
#define TINYJIT_INLINE_VISITS 384
#define TINYJIT_INLINE_GPRS (TINYJIT_LIR_GPRS - 2)
#define TINYJIT_INLINE_FPRS (TINYJIT_LIR_FPRS - TINYJIT_LIR_RESERVED_FPRS)
#define TINYJIT_INLINE_STACK 1024
#define TINYJIT_INLINE_FIELDS 8
#define TINYJIT_INLINE_STORES 8
#define TINYJIT_INLINE_FRAMES 2
#define TINYJIT_INLINE_LOOP_ITERATIONS 65536

typedef enum TinyIvKind {
    IV_UNKNOWN = 0,  /* unbound or unsupported: reading it rejects the callee */
    IV_ARG,          /* boxed: caller register base + slot */
    IV_TVAL,         /* boxed: 16-byte copy in the scratch area */
    IV_I64,          /* unboxed int in loc */
    IV_F64,          /* unboxed float in loc */
    IV_BOOL,         /* 0/1 in loc */
    IV_CONST_INT,
    IV_CONST_FLOAT,
    IV_CONST_BOOL,
    IV_CONST_VALUE,  /* any other callee constant (None, str, ...): stored or returned only */
    IV_FUNC,         /* a Python function found in a class (k.value: its class slot) */
    /* Symbolic objects, never boxed: they can only be called or iterated. */
    IV_BUILTIN,      /* a builtin (k.i: TinyBuiltin; k.value is set too, for frame reconstruction) */
    IV_RANGE,        /* range(...) result (slot: object index) */
    IV_ITER,         /* iterator over a range, list or tuple (slot: object index) */
} TinyIvKind;

typedef enum TinyBuiltin { BUILTIN_LEN = 0, BUILTIN_ABS, BUILTIN_MIN, BUILTIN_MAX, BUILTIN_RANGE, BUILTIN__COUNT } TinyBuiltin;

enum { OBJ_RANGE = 0, OBJ_RANGE_ITER, OBJ_LIST_ITER, OBJ_TUPLE_ITER };

typedef struct TinyIv {
    uint8_t kind;
    uint8_t id;    /* per-path identity for type, truth and shape facts */
    uint16_t slot; /* IV_ARG: argument index */
    sljit_s32 loc;
    sljit_sw locw;
    union {
        int64_t i;
        double f;
        const py_TValue* value;
    } k;
} TinyIv;

/* A range or an iterator: RANGE (a, b, c) = start, stop, step; RANGE_ITER
 * a = current (a location updated in place), b = stop, c = step (a constant);
 * LIST/TUPLE_ITER a = the sequence, b = the index (updated in place). */

typedef struct TinyInlineObject {
    uint8_t kind;
    TinyIv a, b, c;
} TinyInlineObject;

typedef struct TinyInlineField {
    uint8_t object;
    py_Name name;
    TinyIv value;
} TinyInlineField;

enum { STORE_LIST = 0, STORE_ATTR };

/* A heap write, checked where it occurs and performed when the body returns. */
typedef struct TinyInlineStore {
    uint8_t kind;
    TinyIv target; /* the list or instance */
    TinyIv index;  /* STORE_LIST: the (checked, non-negative) index */
    TinyIv value;
    uint32_t slot; /* STORE_ATTR: instance slot */
    py_Name name;
} TinyInlineStore;

/* How the current frame's module namespace is checked against the caller's. */
enum { MODULE_OUTER = 0, MODULE_VALUE, MODULE_CONST };

typedef struct TinyInlineModule {
    uint8_t kind;      /* MODULE_OUTER: the called function in the caller's register */
    bool checked;      /* already checked on this path */
    TinyIv function;   /* MODULE_VALUE: the boxed function value */
    const NameDict* dict; /* MODULE_CONST */
    const Function* fn;   /* MODULE_CONST: the function itself */
} TinyInlineModule;

/* A caller of the frame being expanded (nested inlined call). */
typedef struct TinyInlineFrame {
    FuncDecl* decl;
    RegCode* rc;
    int return_pc;
    unsigned result;
    TinyInlineModule module;
    TinyIv regs[TINYJIT_INLINE_REGS];
} TinyInlineFrame;

/* A loop being expanded (innermost last): its header state and backedge target.
 * One level only: nested loops multiply the work per call (the call costs
 * nothing next to it) and the registers expanded code needs, so the callee's
 * compiled code (a region with allocated registers) runs them better. */
#define TINYJIT_INLINE_LOOPS 1

typedef struct TinyInlineLoop {
    int header, end; /* header PC and the last PC jumping back to it */
    uint8_t depth;   /* frame depth of the loop */
    struct sljit_label* label;
    TinyIv counter;
    bool carried[TINYJIT_INLINE_REGS];
    TinyIv regs[TINYJIT_INLINE_REGS]; /* header locations of the carried registers */
} TinyInlineLoop;

typedef struct TinyInlineEnv {
    FuncDecl* decl; /* the frame being expanded */
    RegCode* rc;
    TinyIv regs[TINYJIT_INLINE_REGS];
    py_Type known[TINYJIT_INLINE_IDS];    /* proven exact type of a boxed value */
    int8_t truth[TINYJIT_INLINE_IDS];     /* proven truthiness, or -1 */
    uintptr_t shape[TINYJIT_INLINE_IDS];  /* proven Shape* of an instance */
    TinyInlineField fields[TINYJIT_INLINE_FIELDS]; /* field reads and pending field writes */
    uint8_t field_count;
    TinyInlineStore stores[TINYJIT_INLINE_STORES];
    uint8_t store_count;
    TinyInlineObject objects[TINYJIT_INLINE_OBJECTS];
    uint8_t object_count;
    TinyInlineModule module;
    TinyInlineFrame frames[TINYJIT_INLINE_FRAMES];
    uint8_t depth;
    uint8_t loop_count; /* loops being expanded, outermost first */
    TinyInlineLoop loops[TINYJIT_INLINE_LOOPS];
    uint8_t next_id;
    uint32_t gpr_mask;
    uint8_t fprs;
    uint16_t stack;
    uint16_t frame_regs;  /* registers of the nested frames being expanded */
    bool version_checked; /* the type_version guard dominates this point */
    /* Heap writes were performed: the original call can no longer run, so
     * failed checks resume the callee in the interpreter instead. */
    bool effects;
} TinyInlineEnv;

/* A failed check that continues the callee in the interpreter at `pc`, with
 * the callee frame rebuilt from these values (outermost frame only). */
typedef struct TinyInlineResume {
    TinyJumpList jumps;
    int pc;
    TinyIv regs[TINYJIT_INLINE_REGS];
    TinyInlineObject objects[TINYJIT_INLINE_OBJECTS];
} TinyInlineResume;

typedef struct TinyInlineCtx {
    FrontendArena env_arena;
    TinyInlineEnv* envs[TINYJIT_INLINE_DEPTH + 1];
    TinyJitEmitter* out; /* NULL during the dry run */
    FuncDecl* decl;
    RegCode* rc;
    unsigned dst;  /* caller register receiving the result */
    unsigned base; /* caller register of argument 0 */
    sljit_sw stack_base;
    uint32_t visits;
    uint32_t max_stack;
    uint32_t max_depth;      /* deepest nested frame (recursion guard) */
    uint32_t max_frame_regs; /* registers of nested frames (value-stack guard) */
    /* Nested callees: retained by the compiled code like the inlined callee,
     * since guards compare their FuncDecl addresses. */
    FuncDecl* nested[TINYJIT_MAX_INLINED];
    uint32_t nested_count;
    uint64_t version; /* type_version every baked cache and method check assumes */
    /* Receiver type/shape seen by the caller's LOAD_METHOD cache (bound calls):
     * plans field reads whose own callee cache was never filled. */
    py_Type hint_type;
    uintptr_t hint_shape;
    int pc; /* callee PC being expanded */
    py_TValue builtin_values[BUILTIN__COUNT]; /* the builtins read at compile time */
    TinyInlineResume* resumes;
    uint32_t resume_count, resume_capacity;
    TinyJitCode* code;     /* the caller's code (owns the global cells) */
    uint32_t cells_wanted; /* dry run: global cells this callee may need */
    bool uses_cells;
    const char* reason;
    TinyJumpList fails; /* -> the original call */
    TinyJumpList dones; /* -> after the call */
} TinyInlineCtx;

#define IEMIT(x) ((x)->out != NULL)

static bool inline_reject(TinyInlineCtx* x, const char* reason) {
    if(x->reason == NULL) x->reason = reason;
    return false;
}

static bool inline_emit_failed(TinyInlineCtx* x) {
    if(IEMIT(x)) x->out->failed = true;
    return false;
}

/* A failed check that resumes the outermost callee in the interpreter at the
 * current PC (see TinyInlineResume); identical consecutive states share a stub. */
/*
 * The register a resume stub rebuilds each range/iterator in (-1: none). A
 * GET_ITER result is usually moved from a temporary into a stack slot; the
 * temporary is dead past its block (temporaries are block-local), so the
 * stack slot owns the object and other temporaries naming it become nil. Two
 * live names for one object are not supported.
 */
static bool inline_object_owners(const TinyIv* regs, const RegCode* rc, int owner[TINYJIT_INLINE_OBJECTS]) {
    for(int k = 0; k < TINYJIT_INLINE_OBJECTS; k++) owner[k] = -1;
    for(unsigned r = 0; r < (unsigned)rc->nregs; r++) {
        const TinyIv* v = &regs[r];
        if(v->kind != IV_RANGE && v->kind != IV_ITER) continue;
        if(v->slot >= TINYJIT_INLINE_OBJECTS) return false;
        int* o = &owner[v->slot];
        const bool temp = r >= (unsigned)rc->temp_base;
        if(*o < 0) {
            *o = (int)r;
        } else if(!temp) {
            if((unsigned)*o < (unsigned)rc->temp_base) return false;
            *o = (int)r;
        }
    }
    return true;
}

static bool inline_resume_guard(TinyInlineCtx* x, TinyInlineEnv* env, struct sljit_jump* jump) {
    if(env->depth != 0) return inline_reject(x, "check after heap writes in a nested frame");
    const unsigned nregs = (unsigned)env->rc->nregs;
    int owner[TINYJIT_INLINE_OBJECTS];
    if(!inline_object_owners(env->regs, env->rc, owner))
        return inline_reject(x, "a range or iterator in two live registers");
    if(!IEMIT(x)) return true;
    if(x->resume_count > 0) {
        TinyInlineResume* last = &x->resumes[x->resume_count - 1];
        if(last->pc == x->pc && memcmp(last->regs, env->regs, nregs * sizeof(TinyIv)) == 0 &&
           memcmp(last->objects, env->objects, sizeof(last->objects)) == 0)
            return jump_list_push(&last->jumps, jump) || inline_emit_failed(x);
    }
    if(x->resume_count == x->resume_capacity) {
        if(x->resume_capacity > UINT32_MAX / 2u) return inline_emit_failed(x);
        const uint32_t capacity = x->resume_capacity == 0 ? 8u : x->resume_capacity * 2u;
        TinyInlineResume* grown = grow_scratch(x->out->arena, x->resumes, x->resume_count,
                                               capacity, sizeof(*grown));
        if(grown == NULL) return inline_emit_failed(x);
        x->resumes = grown;
        x->resume_capacity = capacity;
    }
    TinyInlineResume* resume = &x->resumes[x->resume_count++];
    memset(&resume->jumps, 0, sizeof(resume->jumps));
    resume->jumps.arena = x->out->arena;
    resume->pc = x->pc;
    memcpy(resume->regs, env->regs, sizeof(resume->regs));
    memcpy(resume->objects, env->objects, sizeof(resume->objects));
    return jump_list_push(&resume->jumps, jump) || inline_emit_failed(x);
}

/* A fallible check jumping to the original call. The dry run passes no jump.
 * Heap writes are pending until the body returns, so a check may come anywhere;
 * once writes were performed (loops), checks resume the callee instead. */
static bool inline_guard(TinyInlineCtx* x, TinyInlineEnv* env, struct sljit_jump* jump) {
    if(env->effects) return inline_resume_guard(x, env, jump);
    if(!IEMIT(x)) return true;
    if(!jump_list_push(&x->fails, jump)) return inline_emit_failed(x);
    return true;
}

static bool iv_stack(TinyInlineCtx* x, TinyInlineEnv* env, unsigned size, TinyIv* v) {
    const unsigned offset = (env->stack + 7u) & ~7u;
    if(offset + size > TINYJIT_INLINE_STACK) return inline_reject(x, "scratch area exhausted");
    env->stack = (uint16_t)(offset + size);
    if(env->stack > x->max_stack) x->max_stack = env->stack;
    v->loc = SLJIT_MEM1(SLJIT_SP);
    v->locw = x->stack_base + (sljit_sw)offset;
    return true;
}

static bool iv_new(TinyInlineCtx* x, TinyInlineEnv* env, TinyIvKind kind, TinyIv* v) {
    if(env->next_id >= TINYJIT_INLINE_IDS) return inline_reject(x, "too many values");
    memset(v, 0, sizeof(*v));
    v->kind = (uint8_t)kind;
    v->id = env->next_id++;
    env->known[v->id] = 0;
    env->truth[v->id] = -1;
    env->shape[v->id] = 0;
    switch(kind) {
        case IV_I64:
        case IV_BOOL:
            for(unsigned i = 0; i < TINYJIT_INLINE_GPRS; i++) {
                if((env->gpr_mask & (1u << i)) == 0) {
                    env->gpr_mask |= 1u << i;
                    v->loc = SLJIT_R(2 + i);
                    return true;
                }
            }
            return iv_stack(x, env, 8, v);
        case IV_F64:
            if(env->fprs < TINYJIT_INLINE_FPRS) {
                v->loc = SLJIT_FR(TINYJIT_LIR_RESERVED_FPRS + env->fprs++);
                return true;
            }
            return iv_stack(x, env, 8, v);
        case IV_TVAL: return iv_stack(x, env, (unsigned)sizeof(py_TValue), v);
        default: return true;
    }
}

static bool iv_const(TinyInlineCtx* x, TinyInlineEnv* env, TinyIvKind kind, int64_t i, double f,
                     TinyIv* v) {
    if(!iv_new(x, env, kind, v)) return false;
    if(kind == IV_CONST_FLOAT) v->k.f = f;
    else v->k.i = i;
    return true;
}

static bool iv_is_boxed(const TinyIv* v) { return v->kind == IV_ARG || v->kind == IV_TVAL; }

/* Builtins, ranges and iterators exist only symbolically. */
static bool iv_is_object(const TinyIv* v) { return v->kind >= IV_BUILTIN; }

/* May storing it write a heap reference (so it needs the write barrier)? */
static bool iv_may_reference(const TinyIv* v) {
    return v->kind == IV_ARG || v->kind == IV_TVAL || v->kind == IV_CONST_VALUE || v->kind == IV_FUNC;
}

static void iv_mem(const TinyInlineCtx* x, const TinyIv* v, size_t field, sljit_s32* m, sljit_sw* mw) {
    if(v->kind == IV_ARG) {
        *m = SLJIT_MEM1(SLJIT_S0);
        *mw = field_offset(x->base + v->slot, field);
    } else {
        *m = SLJIT_MEM1(SLJIT_SP);
        *mw = v->locw + (sljit_sw)field;
    }
}

static bool iv_guard_type(TinyInlineCtx* x, TinyInlineEnv* env, const TinyIv* v, py_Type type) {
    if(!iv_is_boxed(v)) return inline_reject(x, "type check of an unboxed value");
    if(env->known[v->id] == type) return true;
    if(env->known[v->id] != 0) return inline_reject(x, "value has another proven type");
    struct sljit_jump* jump = NULL;
    if(IEMIT(x)) {
        sljit_s32 m;
        sljit_sw mw;
        iv_mem(x, v, offsetof(py_TValue, type), &m, &mw);
        sljit_emit_op1(x->out->compiler, SLJIT_MOV_S16, SLJIT_R0, 0, m, mw);
        jump = sljit_emit_cmp(x->out->compiler, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, type);
    }
    if(!inline_guard(x, env, jump)) return false;
    env->known[v->id] = type;
    return true;
}

/* Class layouts and canonical methods were checked at this type_version. */
static bool inline_version_guard(TinyInlineCtx* x, TinyInlineEnv* env) {
    if(env->version_checked) return true;
    struct sljit_jump* jump = NULL;
    if(IEMIT(x))
        jump = sljit_emit_cmp(x->out->compiler, SLJIT_NOT_EQUAL, SLJIT_MEM1(SLJIT_S1),
                              RUN_FIELD(type_version), SLJIT_IMM, (sljit_sw)x->version);
    if(!inline_guard(x, env, jump)) return false;
    env->version_checked = true;
    return true;
}

static bool iv_int_src(TinyInlineCtx* x, TinyInlineEnv* env, const TinyIv* v, sljit_s32* s, sljit_sw* sw) {
    switch(v->kind) {
        case IV_CONST_INT:
            *s = SLJIT_IMM;
            *sw = (sljit_sw)v->k.i;
            return true;
        case IV_I64:
            *s = v->loc;
            *sw = v->locw;
            return true;
        case IV_ARG:
        case IV_TVAL:
            if(!iv_guard_type(x, env, v, tp_int)) return false;
            iv_mem(x, v, offsetof(py_TValue, _i64), s, sw);
            return true;
        default: return inline_reject(x, "operand is not an integer");
    }
}

/* An F64 source. Constants and ints are materialized in `tmp` (FR0/FR1); a
 * boxed operand is checked against `boxed` (exact int or float). */
static bool iv_float_src(TinyInlineCtx* x, TinyInlineEnv* env, const TinyIv* v, py_Type boxed,
                         sljit_s32 tmp, sljit_s32* s, sljit_sw* sw) {
    struct sljit_compiler* c = IEMIT(x) ? x->out->compiler : NULL;
    *s = tmp;
    *sw = 0;
    switch(v->kind) {
        case IV_CONST_FLOAT:
            if(c != NULL) sljit_emit_fset64(c, tmp, v->k.f);
            return true;
        case IV_CONST_INT:
            /* The interpreter converts mixed operands the same way. */
            if(c != NULL) sljit_emit_fset64(c, tmp, (double)v->k.i);
            return true;
        case IV_F64:
            *s = v->loc;
            *sw = v->locw;
            return true;
        case IV_I64:
            if(c != NULL) sljit_emit_fop1(c, SLJIT_CONV_F64_FROM_SW, tmp, 0, v->loc, v->locw);
            return true;
        case IV_ARG:
        case IV_TVAL: {
            if(env->known[v->id] == tp_int || env->known[v->id] == tp_float) boxed = env->known[v->id];
            if(!iv_guard_type(x, env, v, boxed)) return false;
            sljit_s32 m;
            sljit_sw mw;
            iv_mem(x, v, offsetof(py_TValue, _f64), &m, &mw);
            if(boxed == tp_float) {
                *s = m;
                *sw = mw;
            } else if(c != NULL) {
                sljit_emit_fop1(c, SLJIT_CONV_F64_FROM_SW, tmp, 0, m, mw);
            }
            return true;
        }
        default: return inline_reject(x, "operand is not a number");
    }
}

/* dst = 1 when `yes` was taken, else 0. */
static bool inline_set_on(TinyInlineCtx* x, struct sljit_jump* yes, const TinyIv* dst) {
    if(!IEMIT(x)) return true;
    struct sljit_compiler* c = x->out->compiler;
    sljit_emit_op1(c, SLJIT_MOV, dst->loc, dst->locw, SLJIT_IMM, 0);
    struct sljit_jump* done = sljit_emit_jump(c, SLJIT_JUMP);
    struct sljit_label* set = sljit_emit_label(c);
    sljit_emit_op1(c, SLJIT_MOV, dst->loc, dst->locw, SLJIT_IMM, 1);
    struct sljit_label* end = sljit_emit_label(c);
    if(yes == NULL || done == NULL || set == NULL || end == NULL) return inline_emit_failed(x);
    sljit_set_label(yes, set);
    sljit_set_label(done, end);
    return true;
}

/* Python floor division/modulo of constants within the interpreter's fast path. */
static bool inline_fold_int(JitLirOpcode op, int64_t a, int64_t b, int64_t* out) {
    switch(op) {
        case JIT_LIR_ADD_I64: return !__builtin_add_overflow(a, b, out);
        case JIT_LIR_SUB_I64: return !__builtin_sub_overflow(a, b, out);
        case JIT_LIR_MUL_I64: return !__builtin_mul_overflow(a, b, out);
        case JIT_LIR_AND_I64: *out = a & b; return true;
        case JIT_LIR_OR_I64: *out = a | b; return true;
        case JIT_LIR_XOR_I64: *out = a ^ b; return true;
        case JIT_LIR_SHL_I64:
            if(b < 0 || b >= 64) return false;
            *out = (int64_t)((uint64_t)a << b);
            return true;
        case JIT_LIR_SHR_I64:
            if(b < 0 || b >= 64) return false;
            *out = a >> b;
            return true;
        case JIT_LIR_DIV_I64:
        case JIT_LIR_MOD_I64: {
            if(b == 0 || a == INT64_MIN || b == INT64_MIN) return false;
            int64_t q = a / b, r = a % b;
            if(r != 0 && ((r < 0) != (b < 0))) {
                q--;
                r += b;
            }
            *out = op == JIT_LIR_DIV_I64 ? q : r;
            return true;
        }
        default: return false;
    }
}

static bool inline_compare_i64(sljit_s32 condition, int64_t a, int64_t b) {
    switch(condition) {
        case SLJIT_SIG_LESS: return a < b;
        case SLJIT_SIG_LESS_EQUAL: return a <= b;
        case SLJIT_EQUAL: return a == b;
        case SLJIT_NOT_EQUAL: return a != b;
        case SLJIT_SIG_GREATER: return a > b;
        default: return a >= b;
    }
}

/* The type a boxed operand is speculated to have at a callee site: proven,
 * profiled, or 0 (an int in integer operations, a float in float ones). */
static py_Type inline_boxed_type(const TinyInlineEnv* env, const TinyIv* v, const py_Type* profiled, int i) {
    if(env->known[v->id] == tp_int || env->known[v->id] == tp_float) return env->known[v->id];
    return profiled != NULL ? profiled[i] : 0;
}

static bool iv_is_floaty(const TinyIv* v, py_Type boxed) {
    if(v->kind == IV_F64 || v->kind == IV_CONST_FLOAT) return true;
    return iv_is_boxed(v) && boxed == tp_float;
}

static bool iv_is_numeric(const TinyIv* v) {
    return v->kind == IV_ARG || v->kind == IV_TVAL || v->kind == IV_I64 || v->kind == IV_F64 ||
           v->kind == IV_CONST_INT || v->kind == IV_CONST_FLOAT;
}

/* Arithmetic and comparisons; the result replaces register `a`. */
static bool inline_binary(TinyInlineCtx* x, TinyInlineEnv* env, int pc, RegOpcode op, unsigned a,
                          const TinyIv* lhs, const TinyIv* rhs) {
    if(!iv_is_numeric(lhs) || !iv_is_numeric(rhs)) return inline_reject(x, "non-numeric operand");
    py_Type profiled[2];
    const bool have_profile = profile_float_inputs(env->rc, pc, op, profiled);
    const py_Type types[2] = {
        iv_is_boxed(lhs) ? inline_boxed_type(env, lhs, have_profile ? profiled : NULL, 0) : 0,
        iv_is_boxed(rhs) ? inline_boxed_type(env, rhs, have_profile ? profiled : NULL, 1) : 0,
    };
    const bool floating = op == RBC_TRUEDIV || iv_is_floaty(lhs, types[0]) || iv_is_floaty(rhs, types[1]);
    if(!floating && (iv_is_boxed(lhs) || iv_is_boxed(rhs)) && !have_profile &&
       !profile_expects_int(env->rc, pc, op))
        return inline_reject(x, "site sees non-numeric operands");
    struct sljit_compiler* c = IEMIT(x) ? x->out->compiler : NULL;
    TinyIv result;
    if(floating) {
        const JitLirOpcode fop = float_binary_lir(op);
        if(fop == JIT_LIR__COUNT) return inline_reject(x, "float operation without a native form");
        sljit_s32 l, r;
        sljit_sw lw, rw;
        if(is_compare(op)) {
            if(!iv_float_src(x, env, lhs, types[0] ? types[0] : tp_float, SLJIT_FR0, &l, &lw) ||
               !iv_float_src(x, env, rhs, types[1] ? types[1] : tp_float, SLJIT_FR1, &r, &rw) ||
               !iv_new(x, env, IV_BOOL, &result))
                return false;
            if(c != NULL && !inline_set_on(x, sljit_emit_fcmp(c, float_compare_condition(op), l, lw, r, rw),
                                           &result))
                return false;
            env->regs[a] = result;
            return true;
        }
        /* Python raises for both signed zeros; check before touching FR0. */
        if(!iv_float_src(x, env, rhs, types[1] ? types[1] : tp_float, SLJIT_FR1, &r, &rw)) return false;
        if(fop == JIT_LIR_DIV_F64) {
            struct sljit_jump* zero = NULL;
            if(c != NULL) {
                sljit_emit_fset64(c, SLJIT_FR0, 0.0);
                zero = sljit_emit_fcmp(c, SLJIT_ORDERED_EQUAL, r, rw, SLJIT_FR0, 0);
            }
            if(!inline_guard(x, env, zero)) return false;
        }
        if(!iv_float_src(x, env, lhs, types[0] ? types[0] : tp_float, SLJIT_FR0, &l, &lw) ||
           !iv_new(x, env, IV_F64, &result))
            return false;
        if(c != NULL) {
            const sljit_s32 operation = fop == JIT_LIR_ADD_F64 ? SLJIT_ADD_F64
                                        : fop == JIT_LIR_SUB_F64 ? SLJIT_SUB_F64
                                        : fop == JIT_LIR_MUL_F64 ? SLJIT_MUL_F64 : SLJIT_DIV_F64;
            sljit_emit_fop2(c, operation, result.loc, result.locw, l, lw, r, rw);
        }
        env->regs[a] = result;
        return true;
    }

    if(is_compare(op)) {
        const sljit_s32 condition = compare_condition(op);
        if(lhs->kind == IV_CONST_INT && rhs->kind == IV_CONST_INT)
            return iv_const(x, env, IV_CONST_BOOL, inline_compare_i64(condition, lhs->k.i, rhs->k.i), 0,
                            &env->regs[a]);
        sljit_s32 l, r;
        sljit_sw lw, rw;
        if(!iv_int_src(x, env, lhs, &l, &lw) || !iv_int_src(x, env, rhs, &r, &rw) ||
           !iv_new(x, env, IV_BOOL, &result))
            return false;
        if(c != NULL) {
            if(l == SLJIT_IMM) {
                sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, l, lw);
                l = SLJIT_R0;
                lw = 0;
            }
            if(!inline_set_on(x, sljit_emit_cmp(c, condition, l, lw, r, rw), &result)) return false;
        }
        env->regs[a] = result;
        return true;
    }

    const JitLirOpcode iop = int_binary_lir(op);
    if(iop == JIT_LIR__COUNT) return inline_reject(x, "integer operation without a native form");
    if(lhs->kind == IV_CONST_INT && rhs->kind == IV_CONST_INT) {
        int64_t folded;
        /* Overflow and error cases keep the interpreter's behavior: the original call. */
        if(!inline_fold_int(iop, lhs->k.i, rhs->k.i, &folded))
            return inline_reject(x, "constant operation leaves the fast path");
        return iv_const(x, env, IV_CONST_INT, folded, 0, &env->regs[a]);
    }
    sljit_s32 l, r;
    sljit_sw lw, rw;
    if(!iv_int_src(x, env, lhs, &l, &lw) || !iv_int_src(x, env, rhs, &r, &rw) ||
       !iv_new(x, env, IV_I64, &result))
        return false;
    switch(iop) {
        case JIT_LIR_ADD_I64:
        case JIT_LIR_SUB_I64:
        case JIT_LIR_MUL_I64: {
            struct sljit_jump* overflow = NULL;
            if(c != NULL) {
                const sljit_s32 operation = iop == JIT_LIR_ADD_I64 ? SLJIT_ADD
                                            : iop == JIT_LIR_SUB_I64 ? SLJIT_SUB : SLJIT_MUL;
                sljit_emit_op2(c, operation | SLJIT_SET_OVERFLOW, result.loc, result.locw, l, lw, r, rw);
                overflow = sljit_emit_jump(c, SLJIT_OVERFLOW);
            }
            if(!inline_guard(x, env, overflow)) return false;
            break;
        }
        case JIT_LIR_AND_I64:
        case JIT_LIR_OR_I64:
        case JIT_LIR_XOR_I64:
            if(c != NULL)
                sljit_emit_op2(c, iop == JIT_LIR_AND_I64 ? SLJIT_AND : iop == JIT_LIR_OR_I64 ? SLJIT_OR : SLJIT_XOR,
                               result.loc, result.locw, l, lw, r, rw);
            break;
        case JIT_LIR_SHL_I64:
        case JIT_LIR_SHR_I64:
            if(r == SLJIT_IMM) {
                if((sljit_uw)rw >= 64u) return inline_reject(x, "constant shift count out of range");
            } else {
                struct sljit_jump* range = NULL;
                if(c != NULL) range = sljit_emit_cmp(c, SLJIT_GREATER_EQUAL, r, rw, SLJIT_IMM, 64);
                if(!inline_guard(x, env, range)) return false;
            }
            if(c != NULL) {
                if(l == SLJIT_IMM) {
                    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, l, lw);
                    l = SLJIT_R0;
                    lw = 0;
                }
            }
            if(iop == JIT_LIR_SHL_I64) {
                /* a shift losing bits is a bigint in Python: the interpreter's */
                struct sljit_jump* lost = c != NULL ? emit_shl_fits_check(c, l, lw, r, rw, SLJIT_R1) : NULL;
                if(!inline_guard(x, env, lost)) return false;
            }
            if(c != NULL) {
                sljit_emit_op2(c, iop == JIT_LIR_SHL_I64 ? SLJIT_SHL : SLJIT_ASHR, result.loc, result.locw,
                               l, lw, r, rw);
            }
            break;
        case JIT_LIR_DIV_I64:
        case JIT_LIR_MOD_I64:
            if(r == SLJIT_IMM && rw < 1) return inline_reject(x, "constant divisor below one");
            if(c != NULL) {
                /* Zero, INT64_MIN and overflow checks are this call's checks. */
                TinyJumpList checks = {.arena = x->out->arena};
                TinyJumpList* saved = x->out->guard_sink;
                x->out->guard_sink = &checks;
                if(r == SLJIT_IMM)
                    emit_divmod_const(x->out, iop, result.loc, result.locw, l, lw, (int64_t)rw, -1, SLJIT_IMM, 0,
                                      false);
                else emit_divmod(x->out, iop, result.loc, result.locw, l, lw, r, rw, -1, 0);
                x->out->guard_sink = saved;
                bool routed = true;
                for(uint32_t i = 0; routed && i < checks.count; i++) routed = inline_guard(x, env, checks.items[i]);
                jump_list_free(&checks);
                if(!routed) return false;
            } else if(!inline_guard(x, env, NULL)) {
                return false;
            }
            break;
        default: return inline_reject(x, "integer operation without a native form");
    }
    env->regs[a] = result;
    return true;
}

/* R0 = non-zero iff a boxed int/bool is truthy (None is false); other types fail. */
static bool inline_truth_value(TinyInlineCtx* x, TinyInlineEnv* env, const TinyIv* v) {
    struct sljit_compiler* c = IEMIT(x) ? x->out->compiler : NULL;
    const py_Type known = env->known[v->id];
    sljit_s32 m;
    sljit_sw mw;
    if(known == tp_int || known == tp_bool) {
        if(c != NULL) {
            iv_mem(x, v, known == tp_int ? offsetof(py_TValue, _i64) : offsetof(py_TValue, _bool), &m, &mw);
            sljit_emit_op1(c, known == tp_int ? SLJIT_MOV : SLJIT_MOV_U8, SLJIT_R0, 0, m, mw);
        }
        return true;
    }
    if(known != 0) return inline_reject(x, "truthiness of an unsupported type");
    struct sljit_jump *is_int = NULL, *is_bool = NULL, *other = NULL, *done_none = NULL, *done_int = NULL;
    if(c != NULL) {
        iv_mem(x, v, offsetof(py_TValue, type), &m, &mw);
        sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R1, 0, m, mw);
        is_int = sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R1, 0, SLJIT_IMM, tp_int);
        is_bool = sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R1, 0, SLJIT_IMM, tp_bool);
        other = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R1, 0, SLJIT_IMM, tp_NoneType);
    }
    if(!inline_guard(x, env, other)) return false;
    if(c == NULL) return true;
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_IMM, 0);
    done_none = sljit_emit_jump(c, SLJIT_JUMP);
    struct sljit_label* int_label = sljit_emit_label(c);
    iv_mem(x, v, offsetof(py_TValue, _i64), &m, &mw);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, m, mw);
    done_int = sljit_emit_jump(c, SLJIT_JUMP);
    struct sljit_label* bool_label = sljit_emit_label(c);
    iv_mem(x, v, offsetof(py_TValue, _bool), &m, &mw);
    sljit_emit_op1(c, SLJIT_MOV_U8, SLJIT_R0, 0, m, mw);
    struct sljit_label* done = sljit_emit_label(c);
    if(is_int == NULL || is_bool == NULL || done_none == NULL || done_int == NULL ||
       int_label == NULL || bool_label == NULL || done == NULL)
        return inline_emit_failed(x);
    sljit_set_label(is_int, int_label);
    sljit_set_label(is_bool, bool_label);
    sljit_set_label(done_none, done);
    sljit_set_label(done_int, done);
    return true;
}

/* Truthiness of `v`: *known = 0/1 when it is static, otherwise a jump taken
 * when the truthiness equals `when` is emitted into *jump. */
static bool inline_truth_jump(TinyInlineCtx* x, TinyInlineEnv* env, const TinyIv* v, bool when,
                              int* known, struct sljit_jump** jump) {
    struct sljit_compiler* c = IEMIT(x) ? x->out->compiler : NULL;
    *known = -1;
    *jump = NULL;
    switch(v->kind) {
        case IV_CONST_INT:
        case IV_CONST_BOOL: *known = v->k.i != 0; return true;
        case IV_CONST_FLOAT: *known = v->k.f != 0.0; return true;
        case IV_CONST_VALUE:
            if(v->k.value->type != tp_NoneType) return inline_reject(x, "truthiness of a constant object");
            *known = 0;
            return true;
        case IV_UNKNOWN: return inline_reject(x, "truthiness of an unknown value");
        default: break;
    }
    if(env->truth[v->id] >= 0) {
        *known = env->truth[v->id];
        return true;
    }
    switch(v->kind) {
        case IV_I64:
        case IV_BOOL:
            if(c != NULL) *jump = sljit_emit_cmp(c, when ? SLJIT_NOT_EQUAL : SLJIT_EQUAL, v->loc, v->locw, SLJIT_IMM, 0);
            return true;
        case IV_F64:
            if(c != NULL) {
                sljit_emit_fset64(c, SLJIT_FR0, 0.0);
                *jump = sljit_emit_fcmp(c, when ? SLJIT_UNORDERED_OR_NOT_EQUAL : SLJIT_ORDERED_EQUAL,
                                        v->loc, v->locw, SLJIT_FR0, 0);
            }
            return true;
        default:
            if(!iv_is_boxed(v)) return inline_reject(x, "truthiness of a function or iterator");
            if(!inline_truth_value(x, env, v)) return false;
            if(c != NULL) *jump = sljit_emit_cmp(c, when ? SLJIT_NOT_EQUAL : SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, 0);
            return true;
    }
}

static bool inline_walk(TinyInlineCtx* x, int pc, TinyInlineEnv* env, unsigned depth);
static bool inline_backedge(TinyInlineCtx* x, TinyInlineEnv* env, int target);

static TinyInlineEnv* inline_temp_env(TinyInlineCtx* x, unsigned depth) {
    if(x->envs[depth] == NULL)
        x->envs[depth] = FrontendArena__alloc(&x->env_arena, sizeof(*x->envs[depth]));
    return x->envs[depth];
}

/* Follow both sides of a dynamic branch at `from`: `jump` is taken towards
 * `target` (a loop backedge when it lies behind). When the branch decides the
 * truthiness of value `truth_id`, each side records it, so repeated tests of
 * the same value fold away. */
static bool inline_fork_with(TinyInlineCtx* x, TinyInlineEnv* env, unsigned depth, struct sljit_jump* jump,
                             int from, int target, int next, int truth_id, int8_t taken_truth,
                             unsigned taken_reg, const TinyIv* taken_value) {
    if(depth >= TINYJIT_INLINE_DEPTH) return inline_reject(x, "branches nested too deeply");
    if(IEMIT(x) && jump == NULL) return inline_emit_failed(x);
    TinyInlineEnv* fallthrough = inline_temp_env(x, depth + 1);
    if(fallthrough == NULL) return inline_emit_failed(x) || inline_reject(x, "out of memory");
    *fallthrough = *env;
    if(truth_id >= 0) fallthrough->truth[truth_id] = (int8_t)!taken_truth;
    const bool walked = inline_walk(x, next, fallthrough, depth + 1);
    if(!walked) return false;
    if(IEMIT(x)) {
        struct sljit_label* label = sljit_emit_label(x->out->compiler);
        if(label == NULL) return inline_emit_failed(x);
        sljit_set_label(jump, label);
    }
    if(truth_id >= 0) env->truth[truth_id] = taken_truth;
    if(taken_value != NULL) env->regs[taken_reg] = *taken_value;
    x->pc = from; /* checks on the taken edge (a backedge) belong to the branch */
    if(target < from) return inline_backedge(x, env, target);
    return inline_walk(x, target, env, depth + 1);
}

static bool inline_fork(TinyInlineCtx* x, TinyInlineEnv* env, unsigned depth, struct sljit_jump* jump,
                        int from, int target, int next, int truth_id, int8_t taken_truth) {
    return inline_fork_with(x, env, depth, jump, from, target, next, truth_id, taken_truth, 0, NULL);
}

/*
 * A boxed value whose type is unknown where it matters: expand the rest of the
 * path twice from `pc`, the current instruction, once knowing it is `first`
 * (any other type than `second` fails the check) and once knowing it is
 * `second`.
 */
static bool inline_split_type(TinyInlineCtx* x, TinyInlineEnv* env, unsigned depth, const TinyIv* v, int pc,
                              py_Type first, py_Type second) {
    if(depth >= TINYJIT_INLINE_DEPTH) return inline_reject(x, "branches nested too deeply");
    if(!iv_is_boxed(v) || env->known[v->id] != 0) return inline_reject(x, "type split of a known value");
    struct sljit_compiler* c = IEMIT(x) ? x->out->compiler : NULL;
    struct sljit_jump *is_second = NULL, *other = NULL;
    if(c != NULL) {
        sljit_s32 m;
        sljit_sw mw;
        iv_mem(x, v, offsetof(py_TValue, type), &m, &mw);
        sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R0, 0, m, mw);
        is_second = sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, second);
        other = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, first);
        if(is_second == NULL) return inline_emit_failed(x);
    }
    if(!inline_guard(x, env, other)) return false;
    TinyInlineEnv* copy = inline_temp_env(x, depth + 1);
    if(copy == NULL) return inline_emit_failed(x) || inline_reject(x, "out of memory");
    *copy = *env;
    copy->known[v->id] = first;
    const bool walked = inline_walk(x, pc, copy, depth + 1);
    if(!walked) return false;
    if(c != NULL) {
        struct sljit_label* label = sljit_emit_label(c);
        if(label == NULL) return inline_emit_failed(x);
        sljit_set_label(is_second, label);
    }
    env->known[v->id] = second;
    return inline_walk(x, pc, env, depth + 1);
}

/* Store `v` as a complete py_TValue at [base + offset]. Uses R1 and FR0. */
static void inline_store_value(TinyInlineCtx* x, const TinyIv* v, sljit_s32 base, sljit_sw offset) {
    struct sljit_compiler* c = x->out->compiler;
    const sljit_sw payload = offset + (sljit_sw)offsetof(py_TValue, _i64);
    py_TValue constant;
    memset(&constant, 0, sizeof(constant));
    switch(v->kind) {
        case IV_I64:
            sljit_emit_op1(c, SLJIT_MOV, SLJIT_MEM1(base), offset, SLJIT_IMM, scalar_header_word(tp_int));
            sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, v->loc, v->locw);
            sljit_emit_op1(c, SLJIT_MOV, SLJIT_MEM1(base), payload, SLJIT_R1, 0);
            return;
        case IV_BOOL:
            sljit_emit_op1(c, SLJIT_MOV, SLJIT_MEM1(base), offset, SLJIT_IMM, scalar_header_word(tp_bool));
            sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, v->loc, v->locw);
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
            sljit_emit_op1(c, SLJIT_MOV_U8, SLJIT_MEM1(base), offset + (sljit_sw)offsetof(py_TValue, _bool),
                           SLJIT_R1, 0);
#else
            sljit_emit_op1(c, SLJIT_MOV, SLJIT_MEM1(base), payload, SLJIT_R1, 0);
#endif
            return;
        case IV_F64:
            sljit_emit_op1(c, SLJIT_MOV, SLJIT_MEM1(base), offset, SLJIT_IMM, scalar_header_word(tp_float));
            sljit_emit_fop1(c, SLJIT_MOV_F64, SLJIT_FR0, 0, v->loc, v->locw);
            sljit_emit_fop1(c, SLJIT_MOV_F64, SLJIT_MEM1(base), payload, SLJIT_FR0, 0);
            return;
        case IV_ARG:
        case IV_TVAL:
            for(size_t i = 0; i < sizeof(py_TValue); i += sizeof(uint64_t)) {
                sljit_s32 m;
                sljit_sw mw;
                iv_mem(x, v, i, &m, &mw);
                sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, m, mw);
                sljit_emit_op1(c, SLJIT_MOV, SLJIT_MEM1(base), offset + (sljit_sw)i, SLJIT_R1, 0);
            }
            return;
        case IV_CONST_INT: py_newint(&constant, v->k.i); break;
        case IV_CONST_BOOL: py_newbool(&constant, v->k.i != 0); break;
        case IV_CONST_FLOAT: py_newfloat(&constant, v->k.f); break;
        default: constant = *v->k.value; break;
    }
    for(size_t i = 0; i < sizeof(py_TValue); i += sizeof(uint64_t)) {
        uint64_t word;
        memcpy(&word, (const unsigned char*)&constant + i, sizeof(word));
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_MEM1(base), offset + (sljit_sw)i, SLJIT_IMM, (sljit_sw)word);
    }
}

/* R0 = &list[index] of an exact list with a non-negative in-bounds index.
 * Canonical item methods are checked here and guarded by type_version. */
static bool inline_list_item(TinyInlineCtx* x, TinyInlineEnv* env, const TinyIv* list, const TinyIv* index,
                             bool store) {
    py_ItemRef method = tinypy_tpfindmagic(tinypy_typeinfo(tp_list), store ? __setitem__ : __getitem__);
    if(method == NULL || method->type != tp_nativefunc ||
       method->_cfunc != (store ? tinypy_list__setitem__ : tinypy_list__getitem__))
        return inline_reject(x, "list item methods were replaced");
    if(!iv_is_boxed(list)) return inline_reject(x, "subscript of an unboxed value");
    sljit_s32 s;
    sljit_sw sw;
    if(!inline_version_guard(x, env) || !iv_guard_type(x, env, list, tp_list) ||
       !iv_int_src(x, env, index, &s, &sw))
        return false;
    struct sljit_compiler* c = IEMIT(x) ? x->out->compiler : NULL;
    struct sljit_jump* layout = NULL;
    if(c != NULL) {
        sljit_s32 m;
        sljit_sw mw;
        iv_mem(x, list, offsetof(py_TValue, _obj), &m, &mw);
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, m, mw);
        sljit_emit_op1(c,
                       SLJIT_MOV_S16,
                       SLJIT_R1,
                       0,
                       SLJIT_MEM1(SLJIT_R0),
                       offsetof(PyObject, flex) + offsetof(List, item_type));
        layout = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R1, 0, SLJIT_IMM, 0);
    }
    if(!inline_guard(x, env, layout)) return false;
    struct sljit_jump* bounds = NULL;
    if(s == SLJIT_IMM && sw < 0) {
        /* A constant index from the end: length + sw must not be negative. */
        if(sw < -(sljit_sw)INT32_MAX) return inline_reject(x, "constant index out of range");
        if(c != NULL) {
            sljit_s32 m;
            sljit_sw mw;
            iv_mem(x, list, offsetof(py_TValue, _obj), &m, &mw);
            sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, m, mw);
            sljit_emit_op1(c, SLJIT_MOV_S32, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0),
                           (sljit_sw)(offsetof(PyObject, flex) + offsetof(List, length)));
            bounds = sljit_emit_cmp(c, SLJIT_SIG_LESS, SLJIT_R1, 0, SLJIT_IMM, -sw);
        }
        if(!inline_guard(x, env, bounds)) return false;
        if(c == NULL) return true;
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_R0),
                       (sljit_sw)(offsetof(PyObject, flex) + offsetof(List, data)));
        sljit_emit_op2(c, SLJIT_ADD, SLJIT_R1, 0, SLJIT_R1, 0, SLJIT_IMM, sw);
        emit_value_index(c, SLJIT_R0, SLJIT_R0, 0, SLJIT_R1, 0);
        return true;
    }
    if(c != NULL) {
        sljit_s32 m;
        sljit_sw mw;
        iv_mem(x, list, offsetof(py_TValue, _obj), &m, &mw);
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, m, mw);
        sljit_emit_op1(c, SLJIT_MOV_S32, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0),
                       (sljit_sw)(offsetof(PyObject, flex) + offsetof(List, length)));
        /* Unsigned: a negative index also fails. */
        bounds = sljit_emit_cmp(c, SLJIT_LESS_EQUAL, SLJIT_R1, 0, s, sw);
    }
    if(!inline_guard(x, env, bounds)) return false;
    if(c == NULL) return true;
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_R0),
                   (sljit_sw)(offsetof(PyObject, flex) + offsetof(List, data)));
    if(s == SLJIT_IMM) {
        sljit_emit_op2(c, SLJIT_ADD, SLJIT_R0, 0, SLJIT_R0, 0, SLJIT_IMM, sw * (sljit_sw)sizeof(py_TValue));
    } else {
        emit_value_index(c, SLJIT_R0, SLJIT_R0, 0, s, sw);
    }
    return true;
}

/* Would reg_attr_cache_fill() choose this instance slot right now? Mirrors its
 * rules; type_version guards them at run time, the Shape* and nil checks the
 * instance itself. */
static bool inline_shape_slot_valid(py_Type type, uintptr_t shape, py_Name name, int slot) {
    if(type == 0 || shape == 0 || slot < 0 || type == tp_type || type == tp_super) return false;
    const Shape* s = (const Shape*)shape;
    if(slot >= s->slot_count || Shape__lookup(s, name) != slot) return false;
    py_TypeInfo* ti = tinypy_typeinfo(type);
    if(ti == NULL || ti->getattribute != NULL) return false;
    py_Ref cls_var = tinypy_tpfindname(ti, name);
    return !tinypy_is_data_descriptor(cls_var); /* data descriptors win */
}

/* Candidate type and shape of an instance when its site cache says nothing:
 * proven facts, or the caller's receiver feedback for the outer `self`. */
static void inline_instance_hint(const TinyInlineCtx* x, const TinyInlineEnv* env, const TinyIv* object,
                                 py_Type* type, uintptr_t* shape) {
    if(env->shape[object->id] != 0) {
        *type = env->known[object->id];
        *shape = env->shape[object->id];
    } else if(object->kind == IV_ARG && object->slot == 0 && x->hint_shape != 0) {
        *type = x->hint_type;
        *shape = x->hint_shape;
    }
}

/* Check that `object` is a shaped instance of `type` at `shape` (proven facts
 * skip the checks). Leaves R0 = its ShapeStorage* when emitting. */
static bool inline_guard_shape(TinyInlineCtx* x, TinyInlineEnv* env, const TinyIv* object, py_Type type,
                               uintptr_t shape) {
    if(!inline_version_guard(x, env) || !iv_guard_type(x, env, object, type)) return false;
    struct sljit_compiler* c = IEMIT(x) ? x->out->compiler : NULL;
    sljit_s32 m;
    sljit_sw mw;
    if(env->shape[object->id] == shape) {
        if(c != NULL) {
            iv_mem(x, object, offsetof(py_TValue, _obj), &m, &mw);
            sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, m, mw);
            sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_R0), (sljit_sw)offsetof(PyObject, flex));
        }
        return true;
    }
    struct sljit_jump *scalar = NULL, *slots = NULL, *mismatch = NULL;
    if(c != NULL) {
        iv_mem(x, object, offsetof(py_TValue, is_ptr), &m, &mw);
        sljit_emit_op1(c, SLJIT_MOV_U8, SLJIT_R0, 0, m, mw);
        scalar = sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, 0);
    }
    if(!inline_guard(x, env, scalar)) return false;
    if(c != NULL) {
        iv_mem(x, object, offsetof(py_TValue, _obj), &m, &mw);
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, m, mw);
        sljit_emit_op1(c, SLJIT_MOV_S32, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0), (sljit_sw)offsetof(PyObject, slots));
        slots = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R1, 0, SLJIT_IMM, TINYPY_OBJ_SHAPED_SLOTS);
    }
    if(!inline_guard(x, env, slots)) return false;
    if(c != NULL) {
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_R0), (sljit_sw)offsetof(PyObject, flex));
        mismatch = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_MEM1(SLJIT_R0), (sljit_sw)offsetof(ShapeStorage, shape),
                                  SLJIT_IMM, (sljit_sw)shape);
    }
    if(!inline_guard(x, env, mismatch)) return false;
    env->shape[object->id] = shape;
    return true;
}

static bool inline_name(TinyInlineCtx* x, const TinyInlineEnv* env, RegBytecode inst, py_Name* name) {
    if(RBC_BX(inst) >= env->decl->code.names.length) return inline_reject(x, "name out of range");
    *name = c11__getitem(py_Name, &env->decl->code.names, RBC_BX(inst));
    return true;
}

static const RegInlineCache* inline_site(const TinyInlineEnv* env, int pc) {
    const uint16_t index = site_cache_index(env->rc, pc);
    return index != REG_IC_NONE && index < (uint32_t)env->rc->inline_caches.length
               ? c11__at(RegInlineCache, &env->rc->inline_caches, index) : NULL;
}

/* Remember a field value (read or pending write) for later reads. */
static void inline_remember_field(TinyInlineEnv* env, uint8_t object, py_Name name, const TinyIv* value) {
    for(unsigned i = 0; i < env->field_count; i++) {
        if(env->fields[i].object == object && env->fields[i].name == name) {
            env->fields[i].value = *value;
            return;
        }
    }
    if(env->field_count == TINYJIT_INLINE_FIELDS) return;
    TinyInlineField* field = &env->fields[env->field_count++];
    field->object = object;
    field->name = name;
    field->value = *value;
}

/*
 * LOAD_ATTR of an instance slot. The plan comes from the callee's cache for
 * the site, or, when that site has not run yet, from the object's proven
 * shape or the caller's receiver feedback; either way it is re-validated
 * against the current class state and guarded like the interpreter's cache.
 */
static bool inline_load_attr(TinyInlineCtx* x, TinyInlineEnv* env, int pc, RegBytecode inst) {
    const unsigned a = RBC_A(inst);
    const TinyIv object = env->regs[a];
    py_Name name;
    if(!iv_is_boxed(&object)) return inline_reject(x, "attribute of an unboxed value");
    if(!inline_name(x, env, inst, &name)) return false;
    for(unsigned i = 0; i < env->store_count; i++) {
        const TinyInlineStore* store = &env->stores[i];
        if(store->kind == STORE_ATTR && store->name == name && store->target.id != object.id)
            return inline_reject(x, "attribute read may alias a pending write");
    }
    for(unsigned i = 0; i < env->field_count; i++) {
        if(env->fields[i].object == object.id && env->fields[i].name == name) {
            env->regs[a] = env->fields[i].value;
            return true;
        }
    }
    py_Type type = 0;
    uintptr_t shape = 0;
    int slot_index = -1;
    const RegInlineCache* site = inline_site(env, pc);
    if(site != NULL && site->kind == REG_IC_KIND_ATTR && site->variant == REG_ATTR_CACHE_SHAPE_SLOT) {
        type = (py_Type)site->type;
        shape = site->guard0;
        slot_index = (int)site->index0;
    } else {
        inline_instance_hint(x, env, &object, &type, &shape);
    }
    if(slot_index < 0 && shape != 0) slot_index = Shape__lookup((const Shape*)shape, name);
    if(!inline_shape_slot_valid(type, shape, name, slot_index))
        return inline_reject(x, "no valid instance slot for the attribute");
    if(!inline_guard_shape(x, env, &object, type, shape)) return false;
    struct sljit_compiler* c = IEMIT(x) ? x->out->compiler : NULL;
    const sljit_sw slot = (sljit_sw)offsetof(ShapeStorage, values) + (sljit_sw)slot_index * (sljit_sw)sizeof(py_TValue);
    struct sljit_jump* deleted = NULL;
    if(c != NULL) {
        sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0), slot + (sljit_sw)offsetof(py_TValue, type));
        deleted = sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R1, 0, SLJIT_IMM, tp_nil);
    }
    if(!inline_guard(x, env, deleted)) return false;
    TinyIv value;
    if(!iv_new(x, env, IV_TVAL, &value)) return false;
    if(c != NULL) {
        for(size_t i = 0; i < sizeof(py_TValue); i += sizeof(uint64_t)) {
            sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0), slot + (sljit_sw)i);
            sljit_emit_op1(c, SLJIT_MOV, value.loc, value.locw + (sljit_sw)i, SLJIT_R1, 0);
        }
    }
    inline_remember_field(env, object.id, name, &value);
    env->regs[a] = value;
    return true;
}

static bool inline_can_store(TinyInlineCtx* x, const TinyInlineEnv* env, const TinyIv* value) {
    if(value->kind == IV_UNKNOWN) return inline_reject(x, "stores an unknown value");
    if(iv_is_object(value)) return inline_reject(x, "stores a builtin, range or iterator");
    if(env->effects) return true; /* performed immediately */
    if(env->loop_count != 0) return inline_reject(x, "heap write inside a loop");
    if(env->store_count == TINYJIT_INLINE_STORES) return inline_reject(x, "too many heap writes");
    return true;
}

/* STORE_ATTR to an existing instance slot (reg_store_attr_cache_fill's SLOT
 * variant): checked now, written when the body returns. */
static bool inline_store_attr(TinyInlineCtx* x, TinyInlineEnv* env, int pc, RegBytecode inst) {
    const unsigned a = RBC_A(inst);
    if(a + 1u >= (unsigned)env->rc->nregs) return inline_reject(x, "register out of range");
    const TinyIv value = env->regs[a], object = env->regs[a + 1u];
    py_Name name;
    if(!iv_is_boxed(&object)) return inline_reject(x, "attribute write to an unboxed value");
    if(!inline_name(x, env, inst, &name) || !inline_can_store(x, env, &value)) return false;
    py_Type type = 0;
    uintptr_t shape = 0;
    int slot = -1;
    const RegInlineCache* site = inline_site(env, pc);
    if(site != NULL && site->kind == REG_IC_KIND_STORE_ATTR && site->variant == REG_STORE_ATTR_CACHE_SLOT) {
        type = (py_Type)site->type;
        shape = site->guard0;
        slot = (int)site->index0;
    } else {
        inline_instance_hint(x, env, &object, &type, &shape);
    }
    if(slot < 0 && shape != 0) slot = Shape__lookup((const Shape*)shape, name);
    if(type == 0 || shape == 0 || slot < 0 || type == tp_type || type == tp_super ||
       slot >= ((const Shape*)shape)->slot_count || Shape__lookup((const Shape*)shape, name) != slot)
        return inline_reject(x, "no valid instance slot for the attribute write");
    py_TypeInfo* ti = tinypy_typeinfo(type);
    py_Ref cls_var = ti != NULL ? tinypy_tpfindname(ti, name) : NULL;
    if(ti == NULL || ti->setattribute != NULL || tinypy_is_data_descriptor(cls_var))
        return inline_reject(x, "attribute writes are customized");
    if(!inline_guard_shape(x, env, &object, type, shape)) return false;
    if(env->effects) {
        /* R0 = the instance's ShapeStorage. */
        if(IEMIT(x) && iv_may_reference(&value)) {
            struct sljit_compiler* c = x->out->compiler;
            sljit_s32 m;
            sljit_sw mw;
            iv_mem(x, &object, offsetof(py_TValue, _obj), &m, &mw);
            sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, m, mw);
            emit_write_barrier(c, SLJIT_R1, SLJIT_R0);
            sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_R1), (sljit_sw)offsetof(PyObject, flex));
        }
        if(IEMIT(x))
            inline_store_value(x, &value, SLJIT_R0,
                               (sljit_sw)offsetof(ShapeStorage, values) + (sljit_sw)slot * (sljit_sw)sizeof(py_TValue));
    } else {
        TinyInlineStore* store = &env->stores[env->store_count++];
        memset(store, 0, sizeof(*store));
        store->kind = STORE_ATTR;
        store->target = object;
        store->value = value;
        store->slot = (uint32_t)slot;
        store->name = name;
    }
    /* Reads of the same field now see the new value; other objects' cached
     * values of this name might alias it and are dropped. */
    for(unsigned i = 0; i < env->field_count;) {
        if(env->fields[i].name == name && env->fields[i].object != object.id)
            env->fields[i] = env->fields[--env->field_count];
        else
            i++;
    }
    inline_remember_field(env, object.id, name, &value);
    return true;
}

/* LOAD_METHOD of a Python method: resolved through the class now, guarded by
 * type_version and by an instance shape that does not shadow it. */
static bool inline_load_method(TinyInlineCtx* x, TinyInlineEnv* env, int pc, RegBytecode inst) {
    const unsigned a = RBC_A(inst);
    if(a + 1u >= (unsigned)env->rc->nregs) return inline_reject(x, "register out of range");
    const TinyIv object = env->regs[a];
    py_Name name;
    if(!iv_is_boxed(&object)) return inline_reject(x, "method of an unboxed value");
    if(!inline_name(x, env, inst, &name)) return false;
    py_Type type = 0;
    uintptr_t shape = 0;
    const RegInlineCache* site = inline_site(env, pc);
    if(site != NULL && site->kind == REG_IC_KIND_METHOD && site->variant == REG_METHOD_CACHE_BIND_SELF &&
       site->guard0 != 0) {
        type = (py_Type)site->type;
        shape = site->guard0;
    } else {
        inline_instance_hint(x, env, &object, &type, &shape);
    }
    if(type == 0 || shape == 0 || type == tp_type || type == tp_super)
        return inline_reject(x, "method receiver is not a known instance");
    py_TypeInfo* ti = tinypy_typeinfo(type);
    py_Ref method = ti != NULL && ti->getattribute == NULL ? tinypy_tpfindname(ti, name) : NULL;
    if(method == NULL || method->type != tp_function || Shape__lookup((const Shape*)shape, name) >= 0)
        return inline_reject(x, "method is not a plain Python function");
    if(((Function*)py_touserdata(method))->cfunc != NULL) return inline_reject(x, "native method");
    if(!inline_guard_shape(x, env, &object, type, shape)) return false;
    TinyIv function;
    if(!iv_new(x, env, IV_FUNC, &function)) return false;
    function.k.value = method;
    env->regs[a + 1u] = object;
    env->regs[a] = function;
    return true;
}

/* The current frame's function must have no closure (LOAD_NONLOCAL is then a
 * global lookup) and the caller's module (its globals are read through the
 * caller's run state). Checked once per frame and path. */
static bool inline_module_guard(TinyInlineCtx* x, TinyInlineEnv* env) {
    if(env->module.checked) return true;
    struct sljit_compiler* c = IEMIT(x) ? x->out->compiler : NULL;
    struct sljit_jump *type = NULL, *module = NULL, *closure = NULL;
    if(env->module.kind == MODULE_CONST) {
        if(env->module.fn == NULL || env->module.fn->closure != NULL)
            return inline_reject(x, "nested callee has a closure");
        if(c != NULL)
            module = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_MEM1(SLJIT_S1), RUN_FIELD(globals),
                                    SLJIT_IMM, (sljit_sw)(uintptr_t)env->module.dict);
        if(!inline_guard(x, env, module)) return false;
        env->module.checked = true;
        return true;
    }
    const sljit_sw globals = (sljit_sw)(offsetof(PyObject, flex) + offsetof(Function, globals));
    if(c != NULL) {
        if(env->module.kind == MODULE_OUTER) {
            sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0), field_offset(x->dst, offsetof(py_TValue, _obj)));
        } else {
            sljit_s32 m;
            sljit_sw mw;
            iv_mem(x, &env->module.function, offsetof(py_TValue, _obj), &m, &mw);
            sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, m, mw);
        }
        closure = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_MEM1(SLJIT_R0),
                                 (sljit_sw)(offsetof(PyObject, flex) + offsetof(Function, closure)), SLJIT_IMM, 0);
    }
    if(!inline_guard(x, env, closure)) return false;
    if(c != NULL) {
        sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0), globals + (sljit_sw)offsetof(py_TValue, type));
        type = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R1, 0, SLJIT_IMM, tp_module);
    }
    if(!inline_guard(x, env, type)) return false;
    if(c != NULL) {
        /* A module's namespace is the NameDict inside the module object. */
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_R0), globals + (sljit_sw)offsetof(py_TValue, _obj));
        sljit_emit_op2(c, SLJIT_ADD, SLJIT_R0, 0, SLJIT_R0, 0, SLJIT_IMM, (sljit_sw)offsetof(PyObject, flex));
        module = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S1), RUN_FIELD(globals));
    }
    if(!inline_guard(x, env, module)) return false;
    env->module.checked = true;
    return true;
}

/* LOAD_GLOBAL of a module global (the site's cache names its slot); builtins
 * are not inlined. */
/* Which builtin a value of the builtins module is, if the JIT knows it. */
static int inline_builtin_kind(const py_TValue* value) {
    if(value->type == tp_nativefunc) {
        if(value->_cfunc == tinypy_builtins_len) return BUILTIN_LEN;
        if(value->_cfunc == tinypy_builtins_abs) return BUILTIN_ABS;
        return -1;
    }
    if(value->type == tp_function) {
        const Function* fn = py_touserdata((py_Ref)value);
        if(fn->cfunc == tinypy_builtins_min) return BUILTIN_MIN;
        if(fn->cfunc == tinypy_builtins_max) return BUILTIN_MAX;
        return -1;
    }
    if(value->type == tp_type && py_totype((py_Ref)value) == tp_range) return BUILTIN_RANGE;
    return -1;
}

/* The caller code's cell for `name` in `dict` (NULL during the dry run, which
 * only counts). */
static bool inline_cell(TinyInlineCtx* x, NameDict* dict, py_Name name, bool builtin, TinyGlobalCell** out) {
    *out = NULL;
    TinyJitCode* code = x->code;
    if(code == NULL) return inline_reject(x, "no code for global cells");
    if(!IEMIT(x)) {
        if(code->cell_count + ++x->cells_wanted > TINYJIT_MAX_GLOBAL_CELLS)
            return inline_reject(x, "too many inlined globals");
        return true;
    }
    x->uses_cells = true;
    for(uint32_t i = 0; i < code->cell_count; i++) {
        TinyGlobalCell* cell = &code->cells[i];
        if(cell->dict == dict && cell->name == name && cell->builtin == builtin) {
            *out = cell;
            return true;
        }
    }
    if(code->cell_count == TINYJIT_MAX_GLOBAL_CELLS) return inline_emit_failed(x);
    TinyGlobalCell* cell = &code->cells[code->cell_count++];
    cell->dict = dict;
    cell->name = name;
    cell->builtin = builtin;
    cell->index = NameDict__find_index(dict, name);
    cell->version = dict->version;
    *out = cell;
    return true;
}

/* R1 = run->globals, checked to be `dict`. */
static bool inline_globals_guard(TinyInlineCtx* x, TinyInlineEnv* env, const NameDict* dict) {
    struct sljit_jump* jump = NULL;
    if(IEMIT(x)) {
        struct sljit_compiler* c = x->out->compiler;
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_S1), RUN_FIELD(globals));
        jump = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R1, 0, SLJIT_IMM, (sljit_sw)(uintptr_t)dict);
    }
    return inline_guard(x, env, jump);
}

/* A global that the site's cache resolved to a builtin: the name is still
 * absent from the module namespace (its version matches the cell's) and the
 * builtins namespace is unchanged, whose entry was read and identified at
 * compile time. */
static bool inline_load_builtin(TinyInlineCtx* x, TinyInlineEnv* env, unsigned a, py_Name name,
                                const RegInlineCache* site) {
    VM* vm = tinypy_current_vm;
    const py_TValue* module = vm->builtins;
    if(module == NULL || !module->is_ptr || module->_obj == NULL || module->_obj->slots != -1)
        return inline_reject(x, "no builtins module");
    NameDict* builtins = PyObject__dict(module->_obj);
    if((uintptr_t)builtins != site->guard1 || builtins->version != site->version1 ||
       site->index1 >= (uint32_t)builtins->capacity || builtins->items[site->index1].key != name)
        return inline_reject(x, "stale builtin cache");
    const py_TValue* value = &builtins->items[site->index1].value;
    const int kind = inline_builtin_kind(value);
    if(kind < 0) return inline_reject(x, "builtin without an inline form");
    NameDict* globals = (NameDict*)site->guard0;
    if(NameDict__find_index(globals, name) >= 0) return inline_reject(x, "the builtin is shadowed by a global");
    TinyGlobalCell* cell;
    if(!inline_module_guard(x, env) || !inline_cell(x, globals, name, true, &cell) ||
       !inline_globals_guard(x, env, globals))
        return false;
    struct sljit_compiler* c = IEMIT(x) ? x->out->compiler : NULL;
    struct sljit_jump *version = NULL, *table = NULL;
    if(c != NULL) {
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM0(), (sljit_sw)(uintptr_t)&cell->version);
        version = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_MEM1(SLJIT_R1), (sljit_sw)offsetof(NameDict, version),
                                 SLJIT_R0, 0);
    }
    if(!inline_guard(x, env, version)) return false;
    if(c != NULL) {
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_IMM, (sljit_sw)site->guard1);
        table = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_MEM1(SLJIT_R1), (sljit_sw)offsetof(NameDict, version),
                               SLJIT_IMM, (sljit_sw)site->version1);
    }
    if(!inline_guard(x, env, table)) return false;
    x->builtin_values[kind] = *value;
    TinyIv builtin;
    if(!iv_new(x, env, IV_BUILTIN, &builtin)) return false;
    builtin.k.i = kind;
    env->regs[a] = builtin;
    return true;
}

static bool inline_load_global(TinyInlineCtx* x, TinyInlineEnv* env, int pc, RegBytecode inst) {
    const unsigned a = RBC_A(inst);
    py_Name name;
    if(!inline_name(x, env, inst, &name)) return false;
    const RegInlineCache* site = inline_site(env, pc);
    if(site != NULL && site->kind == REG_IC_KIND_GLOBAL && site->variant == REG_GLOBAL_CACHE_BUILTIN &&
       site->guard0 != 0 && site->guard1 != 0)
        return inline_load_builtin(x, env, a, name, site);
    if(site == NULL || site->kind != REG_IC_KIND_GLOBAL || site->variant != REG_GLOBAL_CACHE_GLOBAL ||
       site->guard0 == 0)
        return inline_reject(x, "global site without a module cache");
    NameDict* globals = (NameDict*)site->guard0;
    if(NameDict__find_index(globals, name) < 0) return inline_reject(x, "the global is gone");
    /* The slot comes from the cell (refreshed after failures, e.g. a rehash);
     * the key check proves it still holds the name. */
    TinyGlobalCell* cell;
    if(!inline_module_guard(x, env) || !inline_cell(x, globals, name, false, &cell) ||
       !inline_globals_guard(x, env, globals))
        return false;
    struct sljit_compiler* c = IEMIT(x) ? x->out->compiler : NULL;
    struct sljit_jump *bounds = NULL, *key = NULL;
    if(c != NULL) {
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM0(), (sljit_sw)(uintptr_t)&cell->index);
        bounds = sljit_emit_cmp(c, SLJIT_GREATER_EQUAL | SLJIT_32, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_R1),
                                (sljit_sw)offsetof(NameDict, capacity));
    }
    if(!inline_guard(x, env, bounds)) return false;
    if(c != NULL) {
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R1), (sljit_sw)offsetof(NameDict, items));
        sljit_emit_op2(c, SLJIT_MUL, SLJIT_R0, 0, SLJIT_R0, 0, SLJIT_IMM, (sljit_sw)sizeof(NameDict_KV));
        sljit_emit_op2(c, SLJIT_ADD, SLJIT_R1, 0, SLJIT_R1, 0, SLJIT_R0, 0);
        key = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_MEM1(SLJIT_R1), (sljit_sw)offsetof(NameDict_KV, key),
                             SLJIT_IMM, (sljit_sw)(uintptr_t)name);
    }
    if(!inline_guard(x, env, key)) return false;
    TinyIv value;
    if(!iv_new(x, env, IV_TVAL, &value)) return false;
    if(c != NULL) {
        const sljit_sw at = (sljit_sw)offsetof(NameDict_KV, value);
        for(size_t i = 0; i < sizeof(py_TValue); i += sizeof(uint64_t)) {
            sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_R1), at + (sljit_sw)i);
            sljit_emit_op1(c, SLJIT_MOV, value.loc, value.locw + (sljit_sw)i, SLJIT_R0, 0);
        }
    }
    env->regs[a] = value;
    return true;
}

static bool inline_neg(TinyInlineCtx* x, TinyInlineEnv* env, unsigned a, const TinyIv* v) {
    const bool floating = v->kind == IV_F64 || v->kind == IV_CONST_FLOAT ||
                          (iv_is_boxed(v) && env->known[v->id] == tp_float);
    if(!floating && !(v->kind == IV_I64 || v->kind == IV_CONST_INT || iv_is_boxed(v)))
        return inline_reject(x, "negation of a non-number");
    py_ItemRef method = tinypy_tpfindmagic(tinypy_typeinfo(floating ? tp_float : tp_int), __neg__);
    if(method == NULL || method->type != tp_nativefunc ||
       method->_cfunc != (floating ? tinypy_float__neg__ : tinypy_int__neg__))
        return inline_reject(x, "__neg__ was replaced");
    if(v->kind == IV_CONST_INT && v->k.i != INT64_MIN) return iv_const(x, env, IV_CONST_INT, -v->k.i, 0, &env->regs[a]);
    if(v->kind == IV_CONST_FLOAT) return iv_const(x, env, IV_CONST_FLOAT, 0, -v->k.f, &env->regs[a]);
    if(!inline_version_guard(x, env)) return false;
    struct sljit_compiler* c = IEMIT(x) ? x->out->compiler : NULL;
    TinyIv result;
    sljit_s32 s;
    sljit_sw sw;
    if(floating) {
        if(!iv_float_src(x, env, v, tp_float, SLJIT_FR0, &s, &sw) || !iv_new(x, env, IV_F64, &result)) return false;
        if(c != NULL) sljit_emit_fop1(c, SLJIT_NEG_F64, result.loc, result.locw, s, sw);
    } else {
        if(!iv_int_src(x, env, v, &s, &sw) || !iv_new(x, env, IV_I64, &result)) return false;
        struct sljit_jump* overflow = NULL;
        if(c != NULL) {
            sljit_emit_op2(c, SLJIT_SUB | SLJIT_SET_OVERFLOW, result.loc, result.locw, SLJIT_IMM, 0, s, sw);
            overflow = sljit_emit_jump(c, SLJIT_OVERFLOW);
        }
        if(!inline_guard(x, env, overflow)) return false;
    }
    env->regs[a] = result;
    return true;
}

static bool inline_not(TinyInlineCtx* x, TinyInlineEnv* env, unsigned a, const TinyIv* v) {
    struct sljit_compiler* c = IEMIT(x) ? x->out->compiler : NULL;
    int known;
    struct sljit_jump* unused;
    if(v->kind != IV_I64 && v->kind != IV_BOOL && v->kind != IV_F64 && !iv_is_boxed(v)) {
        if(!inline_truth_jump(x, env, v, true, &known, &unused)) return false;
        return iv_const(x, env, IV_CONST_BOOL, !known, 0, &env->regs[a]);
    }
    if(env->truth[v->id] >= 0) return iv_const(x, env, IV_CONST_BOOL, !env->truth[v->id], 0, &env->regs[a]);
    TinyIv result;
    if(v->kind == IV_BOOL) {
        if(!iv_new(x, env, IV_BOOL, &result)) return false;
        if(c != NULL) sljit_emit_op2(c, SLJIT_XOR, result.loc, result.locw, v->loc, v->locw, SLJIT_IMM, 1);
    } else if(v->kind == IV_I64) {
        if(!iv_new(x, env, IV_BOOL, &result)) return false;
        if(c != NULL && !inline_set_on(x, sljit_emit_cmp(c, SLJIT_EQUAL, v->loc, v->locw, SLJIT_IMM, 0), &result))
            return false;
    } else if(v->kind == IV_F64) {
        if(!iv_new(x, env, IV_BOOL, &result)) return false;
        if(c != NULL) {
            sljit_emit_fset64(c, SLJIT_FR0, 0.0);
            if(!inline_set_on(x, sljit_emit_fcmp(c, SLJIT_ORDERED_EQUAL, v->loc, v->locw, SLJIT_FR0, 0), &result))
                return false;
        }
    } else {
        if(!inline_truth_value(x, env, v) || !iv_new(x, env, IV_BOOL, &result)) return false;
        if(c != NULL && !inline_set_on(x, sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, 0), &result))
            return false;
    }
    env->regs[a] = result;
    return true;
}

/* The exact type a value is known to have without a check, or 0. */
static py_Type iv_static_type(const TinyInlineEnv* env, const TinyIv* v) {
    switch(v->kind) {
        case IV_I64: case IV_CONST_INT: return tp_int;
        case IV_F64: case IV_CONST_FLOAT: return tp_float;
        case IV_BOOL: case IV_CONST_BOOL: return tp_bool;
        case IV_CONST_VALUE: return v->k.value->type;
        case IV_ARG: case IV_TVAL: return env->known[v->id];
        default: return 0;
    }
}

static bool iv_constant_value(const TinyIv* v, py_TValue* out) {
    switch(v->kind) {
        case IV_CONST_INT: py_newint(out, v->k.i); return true;
        case IV_CONST_FLOAT: py_newfloat(out, v->k.f); return true;
        case IV_CONST_BOOL: py_newbool(out, v->k.i != 0); return true;
        case IV_CONST_VALUE: *out = *v->k.value; return true;
        default: return false;
    }
}

static bool type_is_singleton(py_Type type) {
    return type == tp_NoneType || type == tp_NotImplementedType || type == tp_ellipsis;
}

/* IS/IS_NOT with py_isidentical()'s rules: different types are never
 * identical, singletons always are, numbers compare payloads, objects pointers. */
static bool inline_is(TinyInlineCtx* x, TinyInlineEnv* env, unsigned a, const TinyIv* lhs, const TinyIv* rhs,
                      bool negate) {
    if(lhs->kind == IV_UNKNOWN || rhs->kind == IV_UNKNOWN || lhs->kind == IV_FUNC || rhs->kind == IV_FUNC ||
       iv_is_object(lhs) || iv_is_object(rhs))
        return inline_reject(x, "identity of an unknown value");
    const py_Type lt = iv_static_type(env, lhs), rt = iv_static_type(env, rhs);
    if(lt != 0 && rt != 0 && lt != rt) return iv_const(x, env, IV_CONST_BOOL, negate, 0, &env->regs[a]);
    if(lt != 0 && lt == rt && type_is_singleton(lt))
        return iv_const(x, env, IV_CONST_BOOL, !negate, 0, &env->regs[a]);
    py_TValue lv, rv;
    if(iv_constant_value(lhs, &lv) && iv_constant_value(rhs, &rv))
        return iv_const(x, env, IV_CONST_BOOL, py_isidentical(&lv, &rv) != negate, 0, &env->regs[a]);
    struct sljit_compiler* c = IEMIT(x) ? x->out->compiler : NULL;
    TinyIv result;
    /* `v is None` and friends: a type test. */
    const TinyIv* single = type_is_singleton(lt) ? lhs : type_is_singleton(rt) ? rhs : NULL;
    if(single != NULL) {
        const TinyIv* other = single == lhs ? rhs : lhs;
        const py_Type type = single == lhs ? lt : rt;
        if(!iv_is_boxed(other)) return iv_const(x, env, IV_CONST_BOOL, negate, 0, &env->regs[a]);
        if(!iv_new(x, env, IV_BOOL, &result)) return false;
        if(c != NULL) {
            sljit_s32 m;
            sljit_sw mw;
            iv_mem(x, other, offsetof(py_TValue, type), &m, &mw);
            sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R0, 0, m, mw);
            if(!inline_set_on(x, sljit_emit_cmp(c, negate ? SLJIT_NOT_EQUAL : SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, type),
                              &result))
                return false;
        }
        env->regs[a] = result;
        return true;
    }
    /* General case: both as py_TValues, compared like the interpreter. */
    TinyIv boxed[2] = {*lhs, *rhs};
    for(int i = 0; i < 2; i++) {
        if(iv_is_boxed(&boxed[i])) continue;
        TinyIv copy;
        if(!iv_new(x, env, IV_TVAL, &copy)) return false;
        if(c != NULL) inline_store_value(x, &boxed[i], SLJIT_SP, copy.locw);
        boxed[i] = copy;
    }
    if(!iv_new(x, env, IV_BOOL, &result)) return false;
    if(c == NULL) {
        if(!inline_guard(x, env, NULL)) return false;
        env->regs[a] = result;
        return true;
    }
    sljit_s32 lm, rm;
    sljit_sw lw, rw;
    iv_mem(x, &boxed[0], 0, &lm, &lw);
    iv_mem(x, &boxed[1], 0, &rm, &rw);
    TinyJumpList slow = {.arena = x->out->arena};
    bool ok = emit_identity(c, lm, lw, rm, rw, &slow);
    for(uint32_t i = 0; ok && i < slow.count; i++) ok = inline_guard(x, env, slow.items[i]);
    jump_list_free(&slow);
    if(!ok) return inline_emit_failed(x);
    if(negate) sljit_emit_op2(c, SLJIT_XOR, SLJIT_R0, 0, SLJIT_R0, 0, SLJIT_IMM, 1);
    sljit_emit_op1(c, SLJIT_MOV, result.loc, result.locw, SLJIT_R0, 0);
    env->regs[a] = result;
    return true;
}

static bool inline_reg(TinyInlineCtx* x, const TinyInlineEnv* env, unsigned reg) {
    return reg < (unsigned)env->rc->nregs || inline_reject(x, "register out of range");
}

/* Results of instruction expanders that may split the path. */
enum { INLINE_FAIL = 0, INLINE_NEXT, INLINE_WALKED };

/* tp_int/tp_float when known, 0 for a boxed value of unknown type, -1 for a non-number. */
static int iv_number_type(const TinyInlineEnv* env, const TinyIv* v) {
    switch(v->kind) {
        case IV_I64: case IV_CONST_INT: return tp_int;
        case IV_F64: case IV_CONST_FLOAT: return tp_float;
        case IV_ARG: case IV_TVAL: {
            const py_Type type = env->known[v->id];
            return type == 0 ? 0 : (type == tp_int || type == tp_float) ? (int)type : -1;
        }
        default: return -1;
    }
}

static bool inline_canonical(py_Type type, py_Name name, py_CFunction fn) {
    py_ItemRef method = tinypy_tpfindmagic(tinypy_typeinfo(type), name);
    return method != NULL && method->type == tp_nativefunc && method->_cfunc == fn;
}

/* abs(v) of a known int or float (canonical __abs__, guarded by type_version). */
static bool inline_abs(TinyInlineCtx* x, TinyInlineEnv* env, unsigned a, const TinyIv* v, py_Type type) {
    if(!inline_canonical(type, __abs__, type == tp_int ? tinypy_int__abs__ : tinypy_float__abs__))
        return inline_reject(x, "__abs__ was replaced");
    if(v->kind == IV_CONST_INT && v->k.i != INT64_MIN)
        return iv_const(x, env, IV_CONST_INT, v->k.i < 0 ? -v->k.i : v->k.i, 0, &env->regs[a]);
    if(v->kind == IV_CONST_FLOAT) return iv_const(x, env, IV_CONST_FLOAT, 0, __builtin_fabs(v->k.f), &env->regs[a]);
    if(!inline_version_guard(x, env)) return false;
    struct sljit_compiler* c = IEMIT(x) ? x->out->compiler : NULL;
    TinyIv result;
    sljit_s32 s;
    sljit_sw sw;
    if(type == tp_float) {
        if(!iv_float_src(x, env, v, tp_float, SLJIT_FR0, &s, &sw) || !iv_new(x, env, IV_F64, &result)) return false;
        if(c != NULL) sljit_emit_fop1(c, SLJIT_ABS_F64, result.loc, result.locw, s, sw);
        env->regs[a] = result;
        return true;
    }
    if(!iv_int_src(x, env, v, &s, &sw) || !iv_new(x, env, IV_I64, &result)) return false;
    struct sljit_jump *positive = NULL, *overflow = NULL;
    if(c != NULL) {
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, s, sw);
        positive = sljit_emit_cmp(c, SLJIT_SIG_GREATER_EQUAL, SLJIT_R0, 0, SLJIT_IMM, 0);
        sljit_emit_op2(c, SLJIT_SUB | SLJIT_SET_OVERFLOW, SLJIT_R0, 0, SLJIT_IMM, 0, SLJIT_R0, 0);
        overflow = sljit_emit_jump(c, SLJIT_OVERFLOW); /* INT64_MIN: the interpreter decides */
    }
    if(!inline_guard(x, env, overflow)) return false;
    if(c != NULL) {
        struct sljit_label* done = sljit_emit_label(c);
        if(positive == NULL || done == NULL) return inline_emit_failed(x);
        sljit_set_label(positive, done);
        sljit_emit_op1(c, SLJIT_MOV, result.loc, result.locw, SLJIT_R0, 0);
    }
    env->regs[a] = result;
    return true;
}

/* min/max(l, r) of known numbers like builtins_minmax(): r replaces l only when
 * strictly lower (higher), so l wins ties and unordered NaNs. Mixed int/float
 * operands compare as floats and the chosen operand keeps its type. */
static bool inline_minmax(TinyInlineCtx* x, TinyInlineEnv* env, unsigned a, const TinyIv* l, const TinyIv* r,
                          py_Type lt, py_Type rt, bool is_max) {
    struct sljit_compiler* c = IEMIT(x) ? x->out->compiler : NULL;
    TinyIv result;
    sljit_s32 ls, rs;
    sljit_sw lw, rw;
    if(lt == tp_int && rt == tp_int) {
        if(l->kind == IV_CONST_INT && r->kind == IV_CONST_INT) {
            const bool replace = is_max ? r->k.i > l->k.i : r->k.i < l->k.i;
            return iv_const(x, env, IV_CONST_INT, replace ? r->k.i : l->k.i, 0, &env->regs[a]);
        }
        if(!iv_int_src(x, env, l, &ls, &lw) || !iv_int_src(x, env, r, &rs, &rw) || !iv_new(x, env, IV_I64, &result))
            return false;
        if(c != NULL) {
            sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, ls, lw);
            sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, rs, rw);
            emit_select_int(c, is_max);
            sljit_emit_op1(c, SLJIT_MOV, result.loc, result.locw, SLJIT_R0, 0);
        }
        env->regs[a] = result;
        return true;
    }
    if(lt == tp_float && rt == tp_float && l->kind == IV_CONST_FLOAT && r->kind == IV_CONST_FLOAT) {
        const bool replace = is_max ? r->k.f > l->k.f : r->k.f < l->k.f;
        return iv_const(x, env, IV_CONST_FLOAT, 0, replace ? r->k.f : l->k.f, &env->regs[a]);
    }
    if(!iv_float_src(x, env, l, lt, SLJIT_FR0, &ls, &lw) || !iv_float_src(x, env, r, rt, SLJIT_FR1, &rs, &rw))
        return false;
    if(lt == tp_float && rt == tp_float) {
        if(!iv_new(x, env, IV_F64, &result)) return false;
        if(c != NULL) {
            if(ls != SLJIT_FR0) sljit_emit_fop1(c, SLJIT_MOV_F64, SLJIT_FR0, 0, ls, lw);
            if(rs != SLJIT_FR1) sljit_emit_fop1(c, SLJIT_MOV_F64, SLJIT_FR1, 0, rs, rw);
            emit_select_float(c, is_max);
            sljit_emit_fop1(c, SLJIT_MOV_F64, result.loc, result.locw, SLJIT_FR0, 0);
        }
        env->regs[a] = result;
        return true;
    }
    if(!iv_new(x, env, IV_TVAL, &result)) return false;
    if(c != NULL) {
        struct sljit_jump* replace = sljit_emit_fcmp(c, is_max ? SLJIT_ORDERED_GREATER : SLJIT_ORDERED_LESS,
                                                     rs, rw, ls, lw);
        inline_store_value(x, l, SLJIT_SP, result.locw);
        struct sljit_jump* done = sljit_emit_jump(c, SLJIT_JUMP);
        struct sljit_label* other = sljit_emit_label(c);
        inline_store_value(x, r, SLJIT_SP, result.locw);
        struct sljit_label* end = sljit_emit_label(c);
        if(replace == NULL || done == NULL || other == NULL || end == NULL) return inline_emit_failed(x);
        sljit_set_label(replace, other);
        sljit_set_label(done, end);
    }
    env->known[result.id] = 0;
    env->regs[a] = result;
    return true;
}

/* len() of an exact list or tuple (canonical __len__, guarded by type_version). */
static bool inline_len(TinyInlineCtx* x, TinyInlineEnv* env, unsigned a, const TinyIv* v) {
    if(!iv_is_boxed(v)) return inline_reject(x, "len() of an unboxed value");
    if(!inline_canonical(tp_list, __len__, tinypy_list__len__) || !inline_canonical(tp_tuple, __len__, tinypy_tuple__len__))
        return inline_reject(x, "__len__ was replaced");
    const py_Type type = env->known[v->id];
    if(type != 0 && type != tp_list && type != tp_tuple) return inline_reject(x, "len() of an unsupported type");
    if(!inline_version_guard(x, env)) return false;
    TinyIv result;
    if(!iv_new(x, env, IV_I64, &result)) return false;
    struct sljit_compiler* c = IEMIT(x) ? x->out->compiler : NULL;
    sljit_s32 m;
    sljit_sw mw;
    struct sljit_jump *is_tuple = NULL, *other = NULL;
    if(c != NULL) {
        iv_mem(x, v, offsetof(py_TValue, _obj), &m, &mw);
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, m, mw);
        if(type == 0) {
            iv_mem(x, v, offsetof(py_TValue, type), &m, &mw);
            sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R1, 0, m, mw);
            is_tuple = sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R1, 0, SLJIT_IMM, tp_tuple);
            other = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R1, 0, SLJIT_IMM, tp_list);
        }
    }
    if(type == 0 && !inline_guard(x, env, other)) return false;
    if(c != NULL) {
        struct sljit_jump* done = NULL;
        if(type != tp_tuple) {
            sljit_emit_op1(c, SLJIT_MOV_S32, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0),
                           (sljit_sw)(offsetof(PyObject, flex) + offsetof(List, length)));
            if(type == 0) done = sljit_emit_jump(c, SLJIT_JUMP);
        }
        if(type != tp_list) {
            struct sljit_label* tuple = sljit_emit_label(c);
            if(tuple == NULL) return inline_emit_failed(x);
            if(is_tuple != NULL) sljit_set_label(is_tuple, tuple);
            sljit_emit_op1(c, SLJIT_MOV_S32, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0), (sljit_sw)offsetof(PyObject, slots));
        }
        struct sljit_label* end = sljit_emit_label(c);
        if(end == NULL || (type == 0 && done == NULL)) return inline_emit_failed(x);
        if(done != NULL) sljit_set_label(done, end);
        sljit_emit_op1(c, SLJIT_MOV, result.loc, result.locw, SLJIT_R1, 0);
    }
    env->regs[a] = result;
    return true;
}

/* An int part of a range: constants stay, others are copied into an I64. */
static bool inline_int_snapshot(TinyInlineCtx* x, TinyInlineEnv* env, const TinyIv* v, TinyIv* out) {
    if(v->kind == IV_CONST_INT) {
        *out = *v;
        return true;
    }
    sljit_s32 s;
    sljit_sw sw;
    if(!iv_int_src(x, env, v, &s, &sw) || !iv_new(x, env, IV_I64, out)) return false;
    if(IEMIT(x)) sljit_emit_op1(x->out->compiler, SLJIT_MOV, out->loc, out->locw, s, sw);
    return true;
}

static bool inline_add_object(TinyInlineCtx* x, TinyInlineEnv* env, const TinyInlineObject* object,
                              TinyIvKind kind, unsigned a) {
    if(env->object_count == TINYJIT_INLINE_OBJECTS) return inline_reject(x, "too many ranges and iterators");
    TinyIv value;
    if(!iv_new(x, env, kind, &value)) return false;
    value.slot = env->object_count;
    env->objects[env->object_count++] = *object;
    env->regs[a] = value;
    return true;
}

/* range(stop) / range(start, stop[, step]) with int arguments and a constant
 * non-zero step: a symbolic object, only ever iterated. */
static bool inline_range(TinyInlineCtx* x, TinyInlineEnv* env, unsigned a, const TinyIv* args, unsigned argc) {
    if(argc < 1 || argc > 3) return inline_reject(x, "range() arity");
    py_ItemRef init = tinypy_tpfindmagic(tinypy_typeinfo(tp_range), __init__);
    if(!inline_canonical(tp_range, __new__, tinypy_range__new__) || !inline_canonical(tp_range, __iter__, tinypy_range__iter__) ||
       init != tinypy_tpfindmagic(tinypy_typeinfo(tp_object), __init__))
        return inline_reject(x, "range was customized");
    TinyInlineObject object;
    memset(&object, 0, sizeof(object));
    object.kind = OBJ_RANGE;
    if(argc == 3) {
        if(args[2].kind != IV_CONST_INT || args[2].k.i == 0) return inline_reject(x, "range() with a variable step");
        object.c = args[2];
    } else if(!iv_const(x, env, IV_CONST_INT, 1, 0, &object.c)) {
        return false;
    }
    if(!inline_version_guard(x, env)) return false;
    if(argc == 1) {
        if(!iv_const(x, env, IV_CONST_INT, 0, 0, &object.a) || !inline_int_snapshot(x, env, &args[0], &object.b))
            return false;
    } else if(!inline_int_snapshot(x, env, &args[0], &object.a) || !inline_int_snapshot(x, env, &args[1], &object.b)) {
        return false;
    }
    return inline_add_object(x, env, &object, IV_RANGE, a);
}

/* CALL of a builtin read through the builtins cache. */
static int inline_builtin_call(TinyInlineCtx* x, TinyInlineEnv* env, unsigned depth, int pc, RegBytecode inst) {
    const unsigned a = RBC_A(inst), argc = RBC_B(inst);
    if(RBC_C(inst) != 0 || argc > 3 || a + 2u + argc > (unsigned)env->rc->nregs)
        return inline_reject(x, "builtin call shape");
    const TinyIv self = env->regs[a + 1u];
    if(self.kind != IV_CONST_VALUE || self.k.value->type != tp_nil) return inline_reject(x, "bound builtin");
    TinyIv args[3];
    for(unsigned i = 0; i < argc; i++) {
        args[i] = env->regs[a + 2u + i];
        if(args[i].kind == IV_UNKNOWN) return inline_reject(x, "unknown argument");
    }
    const int kind = (int)env->regs[a].k.i;
    switch(kind) {
        case BUILTIN_LEN:
            if(argc != 1) return inline_reject(x, "len() arity");
            return inline_len(x, env, a, &args[0]) ? INLINE_NEXT : INLINE_FAIL;
        case BUILTIN_ABS: {
            if(argc != 1) return inline_reject(x, "abs() arity");
            const int type = iv_number_type(env, &args[0]);
            if(type < 0) return inline_reject(x, "abs() of a non-number");
            if(type == 0)
                return inline_split_type(x, env, depth, &args[0], pc, tp_int, tp_float) ? INLINE_WALKED : INLINE_FAIL;
            return inline_abs(x, env, a, &args[0], (py_Type)type) ? INLINE_NEXT : INLINE_FAIL;
        }
        case BUILTIN_MIN:
        case BUILTIN_MAX: {
            if(argc != 2) return inline_reject(x, "min()/max() of other than two numbers");
            const int lt = iv_number_type(env, &args[0]), rt = iv_number_type(env, &args[1]);
            if(lt < 0 || rt < 0) return inline_reject(x, "min()/max() of a non-number");
            if(lt == 0 || rt == 0)
                return inline_split_type(x, env, depth, lt == 0 ? &args[0] : &args[1], pc, tp_int, tp_float)
                           ? INLINE_WALKED : INLINE_FAIL;
            return inline_minmax(x, env, a, &args[0], &args[1], (py_Type)lt, (py_Type)rt, kind == BUILTIN_MAX)
                       ? INLINE_NEXT : INLINE_FAIL;
        }
        case BUILTIN_RANGE: return inline_range(x, env, a, args, argc) ? INLINE_NEXT : INLINE_FAIL;
        default: return inline_reject(x, "unknown builtin");
    }
}

/* GET_ITER of a range, list or tuple. */
static int inline_get_iter(TinyInlineCtx* x, TinyInlineEnv* env, unsigned depth, int pc, unsigned a,
                           const TinyIv* src) {
    TinyInlineObject object;
    memset(&object, 0, sizeof(object));
    struct sljit_compiler* c = IEMIT(x) ? x->out->compiler : NULL;
    if(src->kind == IV_RANGE) {
        const TinyInlineObject* range = &env->objects[src->slot];
        object.kind = OBJ_RANGE_ITER;
        if(!iv_new(x, env, IV_I64, &object.a)) return INLINE_FAIL;
        if(c != NULL) {
            if(range->a.kind == IV_CONST_INT)
                sljit_emit_op1(c, SLJIT_MOV, object.a.loc, object.a.locw, SLJIT_IMM, (sljit_sw)range->a.k.i);
            else
                sljit_emit_op1(c, SLJIT_MOV, object.a.loc, object.a.locw, range->a.loc, range->a.locw);
        }
        object.b = range->b;
        object.c = range->c;
        return inline_add_object(x, env, &object, IV_ITER, a) ? INLINE_NEXT : INLINE_FAIL;
    }
    if(!iv_is_boxed(src)) return inline_reject(x, "iteration over an unsupported value");
    const py_Type type = env->known[src->id];
    if(type == 0)
        return inline_split_type(x, env, depth, src, pc, tp_list, tp_tuple) ? INLINE_WALKED : INLINE_FAIL;
    if(type != tp_list && type != tp_tuple) return inline_reject(x, "iteration over an unsupported type");
    if(!inline_canonical(type, __iter__, type == tp_list ? tinypy_list__iter__ : tinypy_tuple__iter__))
        return inline_reject(x, "__iter__ was replaced");
    for(unsigned i = 0; i < env->store_count; i++)
        if(env->stores[i].kind == STORE_LIST) return inline_reject(x, "iteration may see a pending list write");
    if(!inline_version_guard(x, env)) return INLINE_FAIL;
    object.kind = type == tp_list ? OBJ_LIST_ITER : OBJ_TUPLE_ITER;
    object.a = *src;
    if(!iv_new(x, env, IV_I64, &object.b)) return INLINE_FAIL;
    if(c != NULL) sljit_emit_op1(c, SLJIT_MOV, object.b.loc, object.b.locw, SLJIT_IMM, 0);
    return inline_add_object(x, env, &object, IV_ITER, a) ? INLINE_NEXT : INLINE_FAIL;
}

/* FOR_* A at a loop header: step the iterator in place; the body sees the item
 * in R[A + 1], the exit leaves R[A + 1] as it was. */
static bool inline_for(TinyInlineCtx* x, TinyInlineEnv* env, unsigned depth, int pc, RegBytecode inst) {
    const unsigned a = RBC_A(inst);
    const int exit = pc + RBC_SBX(inst);
    if(!inline_reg(x, env, a) || !inline_reg(x, env, a + 1u)) return false;
    if(exit <= pc || exit >= env->rc->code.length) return inline_reject(x, "loop exit out of range");
    const TinyIv iter = env->regs[a];
    if(iter.kind != IV_ITER || iter.slot >= env->object_count)
        return inline_reject(x, "iteration over an unknown iterator");
    const TinyInlineObject* o = &env->objects[iter.slot];
    struct sljit_compiler* c = IEMIT(x) ? x->out->compiler : NULL;
    TinyIv item;
    struct sljit_jump* done = NULL;
    if(o->kind == OBJ_RANGE_ITER) {
        if(!iv_new(x, env, IV_I64, &item)) return false;
        if(c != NULL) {
            const sljit_s32 stop = o->b.kind == IV_CONST_INT ? SLJIT_IMM : o->b.loc;
            const sljit_sw stopw = o->b.kind == IV_CONST_INT ? (sljit_sw)o->b.k.i : o->b.locw;
            sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, o->a.loc, o->a.locw);
            done = sljit_emit_cmp(c, o->c.k.i > 0 ? SLJIT_SIG_GREATER_EQUAL : SLJIT_SIG_LESS_EQUAL,
                                  SLJIT_R0, 0, stop, stopw);
            sljit_emit_op1(c, SLJIT_MOV, item.loc, item.locw, SLJIT_R0, 0);
            /* Like RangeIterator__advance(): an overflowing step ends at the stop. */
            sljit_emit_op2(c, SLJIT_ADD | SLJIT_SET_OVERFLOW, o->a.loc, o->a.locw, SLJIT_R0, 0, SLJIT_IMM,
                           (sljit_sw)o->c.k.i);
            struct sljit_jump* fine = sljit_emit_jump(c, SLJIT_NOT_OVERFLOW);
            sljit_emit_op1(c, SLJIT_MOV, o->a.loc, o->a.locw, stop, stopw);
            struct sljit_label* advanced = sljit_emit_label(c);
            if(fine == NULL || advanced == NULL) return false;
            sljit_set_label(fine, advanced);
        }
    } else {
        const bool list = o->kind == OBJ_LIST_ITER;
        if(!iv_new(x, env, IV_TVAL, &item)) return false;
        if(list) {
            struct sljit_jump* layout = NULL;
            if(c != NULL) {
                sljit_s32 m;
                sljit_sw mw;
                iv_mem(x, &o->a, offsetof(py_TValue, _obj), &m, &mw);
                sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, m, mw);
                sljit_emit_op1(c,
                               SLJIT_MOV_S16,
                               SLJIT_R1,
                               0,
                               SLJIT_MEM1(SLJIT_R0),
                               offsetof(PyObject, flex) + offsetof(List, item_type));
                layout = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R1, 0, SLJIT_IMM, 0);
            }
            if(!inline_guard(x, env, layout)) return false;
        }
        if(c != NULL) {
            sljit_s32 m;
            sljit_sw mw;
            iv_mem(x, &o->a, offsetof(py_TValue, _obj), &m, &mw);
            sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, m, mw);
            if(list)
                sljit_emit_op1(c, SLJIT_MOV_S32, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0),
                               (sljit_sw)(offsetof(PyObject, flex) + offsetof(List, length)));
            else
                sljit_emit_op1(c, SLJIT_MOV_S32, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0), (sljit_sw)offsetof(PyObject, slots));
            done = sljit_emit_cmp(c, SLJIT_SIG_GREATER_EQUAL, o->b.loc, o->b.locw, SLJIT_R1, 0);
            if(list)
                sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_R0),
                               (sljit_sw)(offsetof(PyObject, flex) + offsetof(List, data)));
            else
                sljit_emit_op2(c, SLJIT_ADD, SLJIT_R0, 0, SLJIT_R0, 0, SLJIT_IMM, (sljit_sw)offsetof(PyObject, flex));
            emit_value_index(c, SLJIT_R0, SLJIT_R0, 0, o->b.loc, o->b.locw);
            for(size_t i = 0; i < sizeof(py_TValue); i += sizeof(uint64_t)) {
                sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0), (sljit_sw)i);
                sljit_emit_op1(c, SLJIT_MOV, item.loc, item.locw + (sljit_sw)i, SLJIT_R1, 0);
            }
            sljit_emit_op2(c, SLJIT_ADD, o->b.loc, o->b.locw, o->b.loc, o->b.locw, SLJIT_IMM, 1);
        }
    }
    const TinyIv previous = env->regs[a + 1u];
    env->regs[a + 1u] = item;
    return inline_fork_with(x, env, depth, done, pc, exit, pc + 1, -1, 0, a + 1u, &previous);
}

/* A call inside the body: the callee is expanded in place (a nested frame). */
static bool inline_call(TinyInlineCtx* x, TinyInlineEnv* env, int pc, RegBytecode inst) {
    const unsigned a = RBC_A(inst), argc = RBC_B(inst);
    if(RBC_C(inst) != 0 || a + 2u + argc > (unsigned)env->rc->nregs) return inline_reject(x, "call shape");
    if(env->depth == TINYJIT_INLINE_FRAMES) return inline_reject(x, "calls nested too deeply");
    const TinyIv callee = env->regs[a], self = env->regs[a + 1u];
    const bool bound = !(self.kind == IV_CONST_VALUE && self.k.value->type == tp_nil);
    if(bound && self.kind == IV_UNKNOWN) return inline_reject(x, "unknown receiver");
    for(unsigned i = 0; i < argc; i++)
        if(env->regs[a + 2u + i].kind == IV_UNKNOWN) return inline_reject(x, "unknown argument");
    FuncDecl* decl;
    TinyInlineModule module;
    memset(&module, 0, sizeof(module));
    if(callee.kind == IV_FUNC) {
        Function* fn = py_touserdata((py_Ref)callee.k.value); /* a class slot, read at compile time */
        decl = fn->decl;
        if(fn->globals.type != tp_module) return inline_reject(x, "callee without a module");
        module.kind = MODULE_CONST;
        module.dict = PyObject__dict(fn->globals._obj);
        module.fn = fn;
    } else if(iv_is_boxed(&callee)) {
        const RegInlineCache* site = inline_site(env, pc);
        if(site == NULL || site->kind != REG_IC_KIND_CALL || site->variant != REG_CALL_CACHE_PY_SIMPLE ||
           site->argc != argc || site->guard1 == 0)
            return inline_reject(x, "call site without a simple-call cache");
        decl = (FuncDecl*)site->guard1;
        if(!iv_guard_type(x, env, &callee, tp_function)) return false;
        struct sljit_compiler* c = IEMIT(x) ? x->out->compiler : NULL;
        const sljit_sw fn = (sljit_sw)offsetof(PyObject, flex);
        struct sljit_jump *identity = NULL, *native = NULL;
        if(c != NULL) {
            sljit_s32 m;
            sljit_sw mw;
            iv_mem(x, &callee, offsetof(py_TValue, _obj), &m, &mw);
            sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, m, mw);
            identity = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_MEM1(SLJIT_R0), fn + (sljit_sw)offsetof(Function, decl),
                                      SLJIT_IMM, (sljit_sw)(uintptr_t)decl);
        }
        if(!inline_guard(x, env, identity)) return false;
        if(c != NULL)
            native = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_MEM1(SLJIT_R0), fn + (sljit_sw)offsetof(Function, cfunc),
                                    SLJIT_IMM, 0);
        if(!inline_guard(x, env, native)) return false;
        module.kind = MODULE_VALUE;
        module.function = callee;
    } else {
        return inline_reject(x, "call of an unknown callable");
    }
    if(decl->type != FuncType_SIMPLE || decl->args.length != (int)(argc + (bound ? 1u : 0u)))
        return inline_reject(x, "nested callee signature");
    if(Memo__guards_calls(decl)) return inline_reject(x, "memoized callee");
    if(decl == x->decl || decl == env->decl) return inline_reject(x, "recursive call");
    for(unsigned i = 0; i < env->depth; i++)
        if(env->frames[i].decl == decl) return inline_reject(x, "recursive call");
    RegCode* rc = RegVM__ensure_code(decl);
    if(rc == NULL || rc->code.length > TINYJIT_INLINE_CODE || rc->nregs > TINYJIT_INLINE_REGS)
        return inline_reject(x, "nested callee too large");
    bool known = false;
    for(uint32_t i = 0; i < x->nested_count; i++) known |= x->nested[i] == decl;
    if(!known) {
        if(x->nested_count == TINYJIT_MAX_INLINED) return inline_reject(x, "too many nested callees");
        x->nested[x->nested_count++] = decl;
    }
    TinyInlineFrame* frame = &env->frames[env->depth++];
    frame->decl = env->decl;
    frame->rc = env->rc;
    frame->return_pc = pc + 1;
    frame->result = a;
    frame->module = env->module;
    memcpy(frame->regs, env->regs, sizeof(frame->regs));
    TinyIv args[TINYJIT_INLINE_REGS];
    unsigned nargs = 0;
    if(bound) args[nargs++] = self;
    for(unsigned i = 0; i < argc; i++) args[nargs++] = env->regs[a + 2u + i];
    memset(env->regs, 0, sizeof(env->regs));
    memcpy(env->regs, args, sizeof(TinyIv) * nargs);
    env->decl = decl;
    env->rc = rc;
    env->module = module;
    env->frame_regs = (uint16_t)(env->frame_regs + rc->nregs);
    if(env->depth > x->max_depth) x->max_depth = env->depth;
    if(env->frame_regs > x->max_frame_regs) x->max_frame_regs = env->frame_regs;
    return true;
}

/* Copy `from` into `to` (same representation family; `to` has a location). */
static bool inline_move(TinyInlineCtx* x, const TinyIv* from, const TinyIv* to) {
    if(!IEMIT(x) || from->id == to->id) return true;
    struct sljit_compiler* c = x->out->compiler;
    switch(to->kind) {
        case IV_I64:
        case IV_BOOL:
            if(from->kind == IV_CONST_INT || from->kind == IV_CONST_BOOL)
                sljit_emit_op1(c, SLJIT_MOV, to->loc, to->locw, SLJIT_IMM, (sljit_sw)from->k.i);
            else
                sljit_emit_op1(c, SLJIT_MOV, to->loc, to->locw, from->loc, from->locw);
            return true;
        case IV_F64:
            if(from->kind == IV_CONST_FLOAT) {
                sljit_emit_fset64(c, SLJIT_FR0, from->k.f);
                sljit_emit_fop1(c, SLJIT_MOV_F64, to->loc, to->locw, SLJIT_FR0, 0);
            } else if((to->loc & SLJIT_MEM) && (from->loc & SLJIT_MEM)) {
                sljit_emit_fop1(c, SLJIT_MOV_F64, SLJIT_FR0, 0, from->loc, from->locw);
                sljit_emit_fop1(c, SLJIT_MOV_F64, to->loc, to->locw, SLJIT_FR0, 0);
            } else {
                sljit_emit_fop1(c, SLJIT_MOV_F64, to->loc, to->locw, from->loc, from->locw);
            }
            return true;
        case IV_TVAL:
            inline_store_value(x, from, SLJIT_SP, to->locw);
            return true;
        default: return false;
    }
}

/* The representation a loop keeps a register in at its header. */
static uint8_t inline_loop_kind(const TinyIv* v) {
    switch(v->kind) {
        case IV_I64: case IV_CONST_INT: return IV_I64;
        case IV_F64: case IV_CONST_FLOAT: return IV_F64;
        case IV_BOOL: case IV_CONST_BOOL: return IV_BOOL;
        case IV_ARG: case IV_TVAL: case IV_CONST_VALUE: return IV_TVAL;
        case IV_FUNC: return IV_FUNC;
        default: return IV_UNKNOWN;
    }
}

/* The last PC jumping back to `header`, or -1 when it heads no loop. */
static int inline_loop_end(const RegCode* rc, int header) {
    int end = -1;
    for(int pc = header; pc < rc->code.length; pc += instruction_width(rc, pc)) {
        int targets[2];
        const int count = branch_targets(rc, pc, targets);
        for(int i = 0; i < count; i++)
            if(targets[i] == header) end = pc;
    }
    return end;
}

static bool inline_writes_a(RegOpcode op) {
    switch(op) {
        case RBC_NOP: case RBC_SUPER_DATA: case RBC_JUMP: case RBC_JUMP_IF_TRUE: case RBC_JUMP_IF_FALSE:
        case RBC_JUMP_IF_TRUE_OR_POP: case RBC_JUMP_IF_FALSE_OR_POP: case RBC_CMP_BRANCH:
        case RBC_CMP_I8_BRANCH: case RBC_RETURN: case RBC_RETURN_NONE: case RBC_CHECK_BOUND:
        case RBC_STORE_ATTR: case RBC_STORE_ATTR_IC: case RBC_STORE_SUBSCR: case RBC_STORE_GLOBAL:
            return false;
        default: return true;
    }
}

static bool inline_commit(TinyInlineCtx* x, TinyInlineEnv* env);

/*
 * Average iterations per entry of the loop headed by `header` (its exit test
 * is there), from the interpreter's branch profile; -1 when unknown. A loop
 * that runs long is better left to the callee's compiled code (registers
 * allocated over the whole loop) than expanded inline: the call costs little
 * next to it.
 */
#define TINYJIT_INLINE_MAX_TRIPS 16

static int64_t inline_loop_trips(const RegCode* rc, int header, int end) {
    const RegProfileSite* site = RegProfile__site(rc, header);
    if(site == NULL) return -1;
    const uint64_t taken = site->branch.taken, total = taken + site->branch.not_taken;
    if(total == 0) return -1;
    const RegOpcode op = RBC_OP(c11__getitem(RegBytecode, &rc->code, header));
    uint64_t exits;
    if(op == RBC_FOR_ITER || op == RBC_FOR_RANGE || op == RBC_FOR_LIST || op == RBC_FOR_TUPLE) {
        exits = taken; /* taken: exhausted */
    } else {
        int targets[2];
        if(branch_targets(rc, header, targets) == 0) return -1;
        const bool taken_leaves = targets[0] < header || targets[0] > end;
        exits = taken_leaves ? taken : total - taken;
    }
    /* Never seen leaving while profiled: long if it got hot inside one entry,
     * unknown when the profile is too short to tell. */
    if(exits == 0) {
        /* A loop can compile during its first activation, freezing feedback
         * before the old long-loop threshold is reached. With no completed
         * trip sample, keep its existing native loop instead of expanding a
         * potentially unbounded loop into the inliner's stack temporaries. */
        const bool early_loop = rc->function_jit_state == REG_JIT_COMPILED &&
                                rc->function_entries == 1 && total >= TINYPY_JIT_LOOP_THRESHOLD;
        return early_loop || total >= 4u * TINYJIT_INLINE_MAX_TRIPS ? INT64_MAX : -1;
    }
    return (int64_t)(total / exits);
}

/* Entering a loop: the registers it writes move to fixed locations, which the
 * backedge refills. Values it never writes stay where they are. */
static bool inline_enter_loop(TinyInlineCtx* x, TinyInlineEnv* env, int header, int end) {
    if(env->loop_count == TINYJIT_INLINE_LOOPS) return inline_reject(x, "loops nested too deeply");
    if(inline_loop_trips(env->rc, header, end) > TINYJIT_INLINE_MAX_TRIPS)
        return inline_reject(x, "long loop (the compiled callee runs it better)");
    bool written[TINYJIT_INLINE_REGS] = {false};
    bool heap_writes = false;
    const unsigned nregs = (unsigned)env->rc->nregs;
    for(int pc = header; pc <= end; pc += instruction_width(env->rc, pc)) {
        const RegBytecode inst = c11__getitem(RegBytecode, &env->rc->code, pc);
        const RegOpcode op = RBC_OP(inst);
        if(op == RBC_STORE_ATTR || op == RBC_STORE_ATTR_IC || op == RBC_STORE_SUBSCR) heap_writes = true;
        if(op == RBC_FOR_ITER || op == RBC_FOR_RANGE || op == RBC_FOR_LIST || op == RBC_FOR_TUPLE) {
            /* The iterator in R[A] is updated in place; the item lands in R[A + 1]. */
            if(RBC_A(inst) + 1u < nregs) written[RBC_A(inst) + 1u] = true;
            continue;
        }
        if(!inline_writes_a(op)) continue;
        if(RBC_A(inst) < nregs) written[RBC_A(inst)] = true;
        if((op == RBC_LOAD_METHOD || op == RBC_LOAD_METHOD_IC || op == RBC_LOAD_METHOD_CALL_IC) &&
           RBC_A(inst) + 1u < nregs)
            written[RBC_A(inst) + 1u] = true;
    }
    if(heap_writes) {
        /* Writes in a loop cannot wait for the return: perform the pending ones
         * now and every later one immediately; from here on a failed check
         * resumes the callee where it stopped. Field values remembered before
         * the loop may be overwritten by it. */
        if(env->depth != 0) return inline_reject(x, "heap writes in a loop of a nested callee");
        if(!env->effects) {
            if(!inline_commit(x, env)) return false;
            env->store_count = 0;
            env->effects = true;
        }
        env->field_count = 0;
    }
    TinyInlineLoop* loop = &env->loops[env->loop_count];
    memset(loop->carried, 0, sizeof(loop->carried));
    for(unsigned reg = 0; reg < nregs; reg++) {
        /* Temporaries are block-local: none is live at the header. */
        if(reg >= (unsigned)env->rc->temp_base) {
            memset(&env->regs[reg], 0, sizeof(TinyIv));
            continue;
        }
        const TinyIv value = env->regs[reg];
        const uint8_t kind = inline_loop_kind(&value);
        if(!written[reg] || kind == IV_UNKNOWN) continue;
        loop->carried[reg] = true;
        if(kind == IV_FUNC) {
            loop->regs[reg] = value; /* must stay the same function */
            continue;
        }
        TinyIv header_value;
        if(!iv_new(x, env, (TinyIvKind)kind, &header_value)) return false;
        if(!inline_move(x, &value, &header_value)) return inline_emit_failed(x);
        env->regs[reg] = header_value;
        loop->regs[reg] = header_value;
    }
    if(!iv_new(x, env, IV_I64, &loop->counter)) return false;
    loop->label = NULL;
    if(IEMIT(x)) {
        struct sljit_compiler* c = x->out->compiler;
        sljit_emit_op1(c, SLJIT_MOV, loop->counter.loc, loop->counter.locw, SLJIT_IMM, TINYJIT_INLINE_LOOP_ITERATIONS);
        loop->label = sljit_emit_label(c);
        if(loop->label == NULL) return inline_emit_failed(x);
    }
    loop->header = header;
    loop->end = end;
    loop->depth = env->depth;
    env->loop_count++;
    return true;
}

/* A backward jump to the innermost loop's header: refill the header locations
 * (in parallel, through temporaries), count the iteration and jump back. */
static bool inline_backedge(TinyInlineCtx* x, TinyInlineEnv* env, int target) {
    TinyInlineLoop* loop = env->loop_count != 0 ? &env->loops[env->loop_count - 1] : NULL;
    if(loop == NULL || loop->header != target || loop->depth != env->depth)
        return inline_reject(x, "backward jump outside a known loop");
    const unsigned nregs = (unsigned)env->rc->nregs;
    /* Long loops leave before refilling the header: in the outermost frame
     * with no pending writes the callee resumes in the interpreter here (at the
     * jumping instruction); otherwise the original call runs. */
    struct sljit_jump* exhausted = NULL;
    if(IEMIT(x)) {
        struct sljit_compiler* c = x->out->compiler;
        sljit_emit_op2(c, SLJIT_SUB | SLJIT_SET_Z, loop->counter.loc, loop->counter.locw,
                       loop->counter.loc, loop->counter.locw, SLJIT_IMM, 1);
        exhausted = sljit_emit_jump(c, SLJIT_ZERO);
    }
    if(env->depth == 0 && env->store_count == 0 ? !inline_resume_guard(x, env, exhausted)
                                                 : !inline_guard(x, env, exhausted))
        return false;
    TinyIv temps[TINYJIT_INLINE_REGS];
    for(unsigned reg = 0; reg < nregs; reg++) {
        if(!loop->carried[reg]) continue;
        const TinyIv* now = &env->regs[reg];
        const TinyIv* head = &loop->regs[reg];
        if(inline_loop_kind(now) != head->kind)
            return inline_reject(x, "loop changes a value's representation");
        if(head->kind == IV_FUNC) {
            if(now->k.value != head->k.value) return inline_reject(x, "loop changes a called function");
            continue;
        }
        if(now->id == head->id) continue;
        if(!iv_new(x, env, (TinyIvKind)head->kind, &temps[reg]) || !inline_move(x, now, &temps[reg])) return false;
    }
    for(unsigned reg = 0; reg < nregs; reg++) {
        if(!loop->carried[reg] || loop->regs[reg].kind == IV_FUNC || env->regs[reg].id == loop->regs[reg].id)
            continue;
        if(!inline_move(x, &temps[reg], &loop->regs[reg])) return false;
    }
    if(IEMIT(x)) {
        struct sljit_jump* back = sljit_emit_jump(x->out->compiler, SLJIT_JUMP);
        if(back == NULL || loop->label == NULL) return inline_emit_failed(x);
        sljit_set_label(back, loop->label);
    }
    return true;
}

/* Perform the pending heap writes in program order (nothing can fail now). */
static bool inline_commit(TinyInlineCtx* x, TinyInlineEnv* env) {
    for(unsigned i = 0; i < env->store_count; i++) {
        const TinyInlineStore* store = &env->stores[i];
        sljit_s32 s = 0;
        sljit_sw sw = 0;
        if(store->kind == STORE_LIST && !iv_int_src(x, env, &store->index, &s, &sw)) return false;
        if(!IEMIT(x)) continue;
        struct sljit_compiler* c = x->out->compiler;
        sljit_s32 m;
        sljit_sw mw;
        iv_mem(x, &store->target, offsetof(py_TValue, _obj), &m, &mw);
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, m, mw);
        if(iv_may_reference(&store->value)) emit_write_barrier(c, SLJIT_R0, SLJIT_R1);
        if(store->kind == STORE_ATTR) {
            sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_R0), (sljit_sw)offsetof(PyObject, flex));
            inline_store_value(x, &store->value, SLJIT_R0,
                               (sljit_sw)offsetof(ShapeStorage, values) + (sljit_sw)store->slot * (sljit_sw)sizeof(py_TValue));
            continue;
        }
        if(s == SLJIT_IMM && sw < 0) {
            /* From the end (checked when the write was recorded). */
            sljit_emit_op1(c, SLJIT_MOV_S32, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0),
                           (sljit_sw)(offsetof(PyObject, flex) + offsetof(List, length)));
            sljit_emit_op2(c, SLJIT_ADD, SLJIT_R1, 0, SLJIT_R1, 0, SLJIT_IMM, sw);
            sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_R0),
                           (sljit_sw)(offsetof(PyObject, flex) + offsetof(List, data)));
            emit_value_index(c, SLJIT_R0, SLJIT_R0, 0, SLJIT_R1, 0);
            inline_store_value(x, &store->value, SLJIT_R0, 0);
            continue;
        }
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_R0),
                       (sljit_sw)(offsetof(PyObject, flex) + offsetof(List, data)));
        if(s == SLJIT_IMM) {
            sljit_emit_op2(c, SLJIT_ADD, SLJIT_R0, 0, SLJIT_R0, 0, SLJIT_IMM, sw * (sljit_sw)sizeof(py_TValue));
        } else {
            emit_value_index(c, SLJIT_R0, SLJIT_R0, 0, s, sw);
        }
        inline_store_value(x, &store->value, SLJIT_R0, 0);
    }
    return true;
}

/* The outermost return: perform the pending writes, then produce the result. */
static bool inline_finish(TinyInlineCtx* x, TinyInlineEnv* env, const TinyIv* v) {
    if(v->kind == IV_UNKNOWN) return inline_reject(x, "returns an unknown value");
    if(iv_is_object(v)) return inline_reject(x, "returns a builtin, range or iterator");
    if(!inline_commit(x, env)) return false;
    if(!IEMIT(x)) return true;
    struct sljit_compiler* c = x->out->compiler;
    inline_store_value(x, v, SLJIT_S0, field_offset(x->dst, 0));
    if(!jump_list_push(&x->dones, sljit_emit_jump(c, SLJIT_JUMP))) return inline_emit_failed(x);
    return true;
}

/*
 * A resume stub stopped an inlined call inside its callee: build the callee
 * frame the call would have built, exactly where it would have (just above the
 * caller's registers, where the stub already stored the callee's registers and
 * the state of its ranges and iterators), and continue it in the interpreter.
 * Returns 1 with the result in the caller's R[A], or 0 with an exception set
 * (unwound like a failed call).
 */
static sljit_sw SLJIT_FUNC tinyjit_resume_inlined(TinyJitRun* run, py_TValue* values, sljit_sw pcs,
                                                  sljit_sw objects) {
    VM* vm = run->vm;
    RegCode* code = run->code;
    const int call_pc = (int)(pcs & 0xFFFFFF), callee_pc = (int)((pcs >> 24) & 0xFFFFFF);
    const bool bound = ((pcs >> 48) & 1) != 0;
    run->frame->ip = c11__getitem(int32_t, &code->source_ip, call_pc);
    py_TValue* callbase = values + RBC_A(c11__getitem(RegBytecode, &code->code, call_pc));
    Function* fn = py_touserdata(callbase);
    FuncDecl* decl = fn->decl;
    RegCode* callee = decl->regcode;
    jit_trace(decl, "inlined call resumes in the interpreter at callee pc=%d", callee_pc);
    tinyjit_refresh_cells((TinyJitCode*)run->compiled);
    py_TValue* p0 = values + code->nregs;
    py_TValue* argv = p0 + (bound ? 1 : 2);
    struct {
        unsigned kind, reg;
        py_i64 words[3];
    } pending[TINYJIT_INLINE_OBJECTS];
    int count = 0;
    /* Raw iterator state lies beyond the frame: read it before anything allocates. */
    for(int k = 0; k < TINYJIT_INLINE_OBJECTS; k++) {
        const unsigned entry = (unsigned)(((uint64_t)objects >> (16 * k)) & 0xFFFFu);
        if(entry == 0) break;
        pending[count].kind = (entry & 0xFu) - 1u;
        pending[count].reg = (entry >> 4) & 0xFFu;
        memcpy(pending[count].words, argv + callee->nregs + (entry >> 12) * TINYJIT_INLINE_OBJECT_SLOTS,
               sizeof(pending[count].words));
        count++;
    }
    p0[0] = *callbase;
    if(!bound) py_newnil(p0 + 1);
    vm->stack.sp = argv + callee->nregs;
    for(int k = 0; k < count; k++) {
        py_Ref slot = argv + pending[k].reg;
        const py_i64* w = pending[k].words;
        if(pending[k].kind == OBJ_RANGE) {
            Range* range = py_newobject(slot, tp_range, 0, sizeof(Range));
            range->start = w[0];
            range->stop = w[1];
            range->step = w[2];
        } else if(pending[k].kind == OBJ_RANGE_ITER) {
            RangeIterator* it = py_newobject(slot, tp_range_iterator, 0, sizeof(RangeIterator));
            it->range.start = w[0];
            it->range.stop = w[1];
            it->range.step = w[2];
            it->current = w[0];
        } else {
            /* The slot holds the sequence: iterate it like GET_ITER, then skip ahead. */
            const bool list = pending[k].kind == OBJ_LIST_ITER;
            if(!(list ? tinypy_list__iter__ : tinypy_tuple__iter__)(1, slot)) {
                vm->stack.sp = p0;
                return 0;
            }
            *slot = *py_retval();
            if(list) ((list_iterator*)py_touserdata(slot))->index = (int)w[0];
            else ((tuple_iterator*)py_touserdata(slot))->index = (int)w[0];
        }
    }
    vm->curr_function = p0;
    py_Frame frame;
    frame.f_back = vm->top_frame;
    frame.co = &decl->code;
    frame.p0 = p0;
    frame.module = fn->module;
    frame.globals = &fn->globals;
    frame.locals = argv;
    frame.is_locals_special = false;
    frame.ip = c11__getitem(int32_t, &callee->source_ip, callee_pc);
    frame.storage_kind = FRAME_STORAGE_NATIVE;
    c11_vector__ctor(&frame.exc_stack, sizeof(FrameExcInfo));
    vm->top_frame = &frame;
    vm->recursion_depth++;
    const FrameResult result = RegVM__resume_frame(vm, callee, callee_pc);
    vm->stack.sp = p0;
    if(result == RES_RETURN) *callbase = vm->last_retval;
    run->caches = (RegInlineCache*)code->inline_caches.data;
    run->type_version = vm->type_version;
    run->helper_calls++;
    return result == RES_RETURN;
}

/* A raw 64-bit integer part of a range or iterator. Uses R1. */
static void inline_store_word(TinyInlineCtx* x, const TinyIv* v, sljit_sw offset) {
    struct sljit_compiler* c = x->out->compiler;
    if(v->kind == IV_CONST_INT) {
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_MEM1(SLJIT_S0), offset, SLJIT_IMM, (sljit_sw)v->k.i);
    } else {
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, v->loc, v->locw);
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_MEM1(SLJIT_S0), offset, SLJIT_R1, 0);
    }
}

/* Out of line: each resume stub stores the callee frame and calls
 * tinyjit_resume_inlined(); the call's result or error follows. */
static bool inline_emit_resumes(TinyInlineCtx* x, unsigned caller_nregs, bool bound, int call_pc) {
    TinyJitEmitter* out = x->out;
    struct sljit_compiler* c = out->compiler;
    const unsigned window = bound ? 1u : 2u, nregs = (unsigned)x->rc->nregs;
    for(uint32_t s = 0; s < x->resume_count; s++) {
        TinyInlineResume* resume = &x->resumes[s];
        if(!jump_list_bind(&resume->jumps, sljit_emit_label(c))) return false;
        int owner[TINYJIT_INLINE_OBJECTS];
        if(!inline_object_owners(resume->regs, x->rc, owner)) return false;
        uint64_t objects = 0;
        unsigned extra = 0;
        for(unsigned i = 0; i < nregs; i++) {
            const TinyIv* v = &resume->regs[i];
            const sljit_sw at = field_offset(caller_nregs + window + i, 0);
            const bool dead_name = (v->kind == IV_RANGE || v->kind == IV_ITER) && owner[v->slot] != (int)i;
            if(v->kind == IV_UNKNOWN || dead_name) {
                for(size_t w = 0; w < sizeof(py_TValue); w += sizeof(uint64_t))
                    sljit_emit_op1(c, SLJIT_MOV, SLJIT_MEM1(SLJIT_S0), at + (sljit_sw)w, SLJIT_IMM, 0);
            } else if(v->kind == IV_BUILTIN) {
                TinyIv constant = *v;
                constant.kind = IV_CONST_VALUE;
                constant.k.value = &x->builtin_values[v->k.i];
                inline_store_value(x, &constant, SLJIT_S0, at);
            } else if(v->kind == IV_RANGE || v->kind == IV_ITER) {
                const TinyInlineObject* o = &resume->objects[v->slot];
                const sljit_sw state =
                    field_offset(caller_nregs + window + nregs + extra * TINYJIT_INLINE_OBJECT_SLOTS, 0);
                if(o->kind == OBJ_LIST_ITER || o->kind == OBJ_TUPLE_ITER) {
                    inline_store_value(x, &o->a, SLJIT_S0, at);
                    inline_store_word(x, &o->b, state);
                } else {
                    for(size_t w = 0; w < sizeof(py_TValue); w += sizeof(uint64_t))
                        sljit_emit_op1(c, SLJIT_MOV, SLJIT_MEM1(SLJIT_S0), at + (sljit_sw)w, SLJIT_IMM, 0);
                    inline_store_word(x, &o->a, state);
                    inline_store_word(x, &o->b, state + 8);
                    inline_store_word(x, &o->c, state + 16);
                }
                objects |= (uint64_t)((o->kind + 1u) | (i << 4) | (extra << 12)) << (16u * extra);
                extra++;
            } else {
                inline_store_value(x, v, SLJIT_S0, at);
            }
        }
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_S1, 0);
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_S0, 0);
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R2, 0, SLJIT_IMM,
                       (sljit_sw)((uint64_t)call_pc | ((uint64_t)resume->pc << 24) | ((uint64_t)bound << 48)));
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R3, 0, SLJIT_IMM, (sljit_sw)objects);
        sljit_emit_icall(c, SLJIT_CALL, SLJIT_ARGS4(W, P, P, W, W), SLJIT_IMM,
                         SLJIT_FUNC_ADDR(tinyjit_resume_inlined));
        remember_target(out, sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, 0), call_pc,
                        TINYJIT_TARGET_ERROR);
        if(!jump_list_push(&x->dones, sljit_emit_jump(c, SLJIT_JUMP))) return false;
    }
    return sljit_get_compiler_error(c) == SLJIT_SUCCESS && !out->failed;
}

/* A nested frame returns `v`: resume its caller after the call. */
static int inline_pop_frame(TinyInlineEnv* env, const TinyIv* v) {
    TinyInlineFrame* frame = &env->frames[--env->depth];
    env->frame_regs = (uint16_t)(env->frame_regs - env->rc->nregs);
    env->decl = frame->decl;
    env->rc = frame->rc;
    env->module = frame->module;
    memcpy(env->regs, frame->regs, sizeof(env->regs));
    env->regs[frame->result] = *v;
    while(env->loop_count != 0 && env->loops[env->loop_count - 1].depth > env->depth) env->loop_count--;
    return frame->return_pc;
}

/* Reuse registers between instructions, retaining every alias that can still
 * be read or reconstructed (including pending writes and loop backedges).
 * Within an instruction iv_new reserves temporaries until the next boundary. */
static uint32_t inline_gpr_bit(const TinyIv* v) {
    if((v->kind != IV_I64 && v->kind != IV_BOOL) || (v->loc & SLJIT_MEM)) return 0;
    for(unsigned i = 0; i < TINYJIT_INLINE_GPRS; i++)
        if(v->loc == SLJIT_R(2 + (sljit_s32)i)) return 1u << i;
    return 0;
}

static void inline_reclaim_gprs(TinyInlineEnv* env) {
    uint32_t live = 0;
    for(unsigned i = 0; i < TINYJIT_INLINE_REGS; i++) live |= inline_gpr_bit(&env->regs[i]);
    for(unsigned d = 0; d < env->depth; d++)
        for(unsigned i = 0; i < TINYJIT_INLINE_REGS; i++) live |= inline_gpr_bit(&env->frames[d].regs[i]);
    for(unsigned i = 0; i < env->field_count; i++) live |= inline_gpr_bit(&env->fields[i].value);
    for(unsigned i = 0; i < env->store_count; i++) {
        live |= inline_gpr_bit(&env->stores[i].target);
        live |= inline_gpr_bit(&env->stores[i].index);
        live |= inline_gpr_bit(&env->stores[i].value);
    }
    for(unsigned i = 0; i < env->object_count; i++) {
        live |= inline_gpr_bit(&env->objects[i].a);
        live |= inline_gpr_bit(&env->objects[i].b);
        live |= inline_gpr_bit(&env->objects[i].c);
    }
    for(unsigned i = 0; i < env->loop_count; i++) {
        live |= inline_gpr_bit(&env->loops[i].counter);
        for(unsigned r = 0; r < TINYJIT_INLINE_REGS; r++)
            if(env->loops[i].carried[r]) live |= inline_gpr_bit(&env->loops[i].regs[r]);
    }
    env->gpr_mask = live;
}

static bool inline_walk(TinyInlineCtx* x, int pc, TinyInlineEnv* env, unsigned depth) {
    for(;;) {
        inline_reclaim_gprs(env);
        RegCode* rc = env->rc;
        if(pc < 0 || pc >= rc->code.length) return inline_reject(x, "falls off the end of the body");
        if(++x->visits > TINYJIT_INLINE_VISITS) return inline_reject(x, "body too large");
        if(IEMIT(x) && (x->out->failed || sljit_get_compiler_error(x->out->compiler) != SLJIT_SUCCESS))
            return false;
        while(env->loop_count != 0) {
            const TinyInlineLoop* inner = &env->loops[env->loop_count - 1];
            if(inner->depth != env->depth) break;
            if(pc == inner->header) return inline_reject(x, "loop header reached without a backedge");
            if(pc >= inner->header && pc <= inner->end) break;
            env->loop_count--; /* left the loop */
        }
        {
            const int end = inline_loop_end(rc, pc);
            if(end >= 0 && !inline_enter_loop(x, env, pc, end)) return false;
        }
        const RegBytecode inst = c11__getitem(RegBytecode, &rc->code, pc);
        const RegOpcode op = RBC_OP(inst);
        const unsigned a = RBC_A(inst), b = RBC_B(inst), d = RBC_C(inst);
        x->pc = pc;
        switch(op) {
            case RBC_NOP: break;
            case RBC_GET_ITER: {
                if(!inline_reg(x, env, a) || !inline_reg(x, env, b)) return false;
                const TinyIv src = env->regs[b];
                const int result = inline_get_iter(x, env, depth, pc, a, &src);
                if(result == INLINE_FAIL) return false;
                if(result == INLINE_WALKED) return true;
                break;
            }
            case RBC_FOR_ITER: case RBC_FOR_RANGE: case RBC_FOR_LIST: case RBC_FOR_TUPLE:
                return inline_for(x, env, depth, pc, inst);
            case RBC_CHECK_BOUND:
                if(!inline_reg(x, env, a)) return false;
                if(env->regs[a].kind == IV_UNKNOWN) return inline_reject(x, "possibly unbound local");
                break;
            case RBC_MOVE:
                if(!inline_reg(x, env, a) || !inline_reg(x, env, b)) return false;
                env->regs[a] = env->regs[b];
                break;
            case RBC_LOAD_I16:
                if(!inline_reg(x, env, a) || !iv_const(x, env, IV_CONST_INT, RBC_SBX(inst), 0, &env->regs[a]))
                    return false;
                break;
            case RBC_LOAD_BOOL:
                if(!inline_reg(x, env, a) || !iv_const(x, env, IV_CONST_BOOL, b != 0, 0, &env->regs[a]))
                    return false;
                break;
            case RBC_LOAD_NONE:
            case RBC_LOAD_NIL:
                if(!inline_reg(x, env, a) || !iv_new(x, env, IV_CONST_VALUE, &env->regs[a])) return false;
                env->regs[a].k.value = op == RBC_LOAD_NONE ? py_None() : py_NIL();
                break;
            case RBC_LOAD_CONST: {
                if(!inline_reg(x, env, a)) return false;
                if(RBC_BX(inst) >= env->decl->code.consts.length) return inline_reject(x, "constant out of range");
                const py_TValue* value = c11__at(py_TValue, &env->decl->code.consts, RBC_BX(inst));
                bool ok;
                if(value->type == tp_int) ok = iv_const(x, env, IV_CONST_INT, value->_i64, 0, &env->regs[a]);
                else if(value->type == tp_float) ok = iv_const(x, env, IV_CONST_FLOAT, 0, value->_f64, &env->regs[a]);
                else if(value->type == tp_bool) ok = iv_const(x, env, IV_CONST_BOOL, value->_bool, 0, &env->regs[a]);
                else {
                    ok = iv_new(x, env, IV_CONST_VALUE, &env->regs[a]);
                    env->regs[a].k.value = value;
                }
                if(!ok) return false;
                break;
            }
            case RBC_RETURN:
            case RBC_RETURN_NONE: {
                TinyIv result;
                if(op == RBC_RETURN) {
                    if(!inline_reg(x, env, a)) return false;
                    result = env->regs[a];
                } else {
                    if(!iv_new(x, env, IV_CONST_VALUE, &result)) return false;
                    result.k.value = py_None();
                }
                if(result.kind == IV_UNKNOWN) return inline_reject(x, "returns an unknown value");
                if(env->depth == 0) return inline_finish(x, env, &result);
                pc = inline_pop_frame(env, &result);
                continue;
            }
            case RBC_JUMP: {
                const int next = pc + RBC_SBX(inst);
                if(next < 0 || next >= rc->code.length) return inline_reject(x, "jump out of range");
                if(next <= pc) return inline_backedge(x, env, next);
                pc = next;
                continue;
            }
            case RBC_JUMP_IF_TRUE: case RBC_JUMP_IF_FALSE:
            case RBC_JUMP_IF_TRUE_OR_POP: case RBC_JUMP_IF_FALSE_OR_POP: {
                if(!inline_reg(x, env, a)) return false;
                const int target = pc + RBC_SBX(inst);
                if(target < 0 || target == pc || target >= rc->code.length) return inline_reject(x, "branch out of range");
                const bool when = op == RBC_JUMP_IF_TRUE || op == RBC_JUMP_IF_TRUE_OR_POP;
                const TinyIv value = env->regs[a];
                int known;
                struct sljit_jump* jump;
                if(!inline_truth_jump(x, env, &value, when, &known, &jump)) return false;
                if(known >= 0) {
                    if((known != 0) != when) break;
                    if(target < pc) return inline_backedge(x, env, target);
                    pc = target;
                    continue;
                }
                return inline_fork(x, env, depth, jump, pc, target, pc + 1, value.id, (int8_t)when);
            }
            case RBC_CMP_BRANCH: case RBC_CMP_I8_BRANCH: {
                if(pc + 1 >= rc->code.length) return inline_reject(x, "truncated branch");
                const RegBytecode ext = c11__getitem(RegBytecode, &rc->code, pc + 1);
                const RegOpcode cmp = compare_from_code(d);
                if(RBC_OP(ext) != RBC_SUPER_DATA || cmp == RBC_NOP) return inline_reject(x, "malformed branch");
                const int target = pc + 1 + RBC_SBX(ext), next = pc + 2 + RBC_A(ext);
                if(target < 0 || target == pc || next <= pc || target >= rc->code.length || next >= rc->code.length)
                    return inline_reject(x, "branch out of range");
                if(!inline_reg(x, env, a) || (op == RBC_CMP_BRANCH && !inline_reg(x, env, b))) return false;
                const bool on_true = (d & REG_CMP_BRANCH_TRUE) != 0;
                TinyIv lhs = env->regs[a], rhs;
                if(op == RBC_CMP_I8_BRANCH) {
                    if(!iv_const(x, env, IV_CONST_INT, (int8_t)b, 0, &rhs)) return false;
                } else {
                    rhs = env->regs[b];
                }
                if(!iv_is_numeric(&lhs) || !iv_is_numeric(&rhs)) return inline_reject(x, "non-numeric comparison");
                const py_Type lt = iv_is_boxed(&lhs) ? inline_boxed_type(env, &lhs, NULL, 0) : 0;
                const py_Type rt = iv_is_boxed(&rhs) ? inline_boxed_type(env, &rhs, NULL, 1) : 0;
                const bool floating = iv_is_floaty(&lhs, lt) || iv_is_floaty(&rhs, rt);
                struct sljit_compiler* c = IEMIT(x) ? x->out->compiler : NULL;
                struct sljit_jump* jump = NULL;
                sljit_s32 l, r;
                sljit_sw lw, rw;
                if(!floating) {
                    const sljit_s32 condition = compare_condition(cmp);
                    if(lhs.kind == IV_CONST_INT && rhs.kind == IV_CONST_INT) {
                        const bool taken = inline_compare_i64(condition, lhs.k.i, rhs.k.i) == on_true;
                        if(taken && target < pc) return inline_backedge(x, env, target);
                        pc = taken ? target : next;
                        continue;
                    }
                    if(!iv_int_src(x, env, &lhs, &l, &lw) || !iv_int_src(x, env, &rhs, &r, &rw)) return false;
                    if(c != NULL) {
                        if(l == SLJIT_IMM) {
                            sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, l, lw);
                            l = SLJIT_R0;
                            lw = 0;
                        }
                        jump = sljit_emit_cmp(c, on_true ? condition : invert_condition(condition), l, lw, r, rw);
                    }
                } else {
                    if(!iv_float_src(x, env, &lhs, lt ? lt : tp_float, SLJIT_FR0, &l, &lw) ||
                       !iv_float_src(x, env, &rhs, rt ? rt : tp_float, SLJIT_FR1, &r, &rw))
                        return false;
                    const sljit_s32 condition = float_compare_condition(cmp);
                    if(c != NULL) jump = sljit_emit_fcmp(c, on_true ? condition : (condition ^ 1), l, lw, r, rw);
                }
                return inline_fork(x, env, depth, jump, pc, target, next, -1, 0);
            }
            case RBC_NOT:
                if(!inline_reg(x, env, a) || !inline_reg(x, env, b)) return false;
                if(!inline_not(x, env, a, &env->regs[b])) return false;
                break;
            case RBC_IS: case RBC_IS_NOT: {
                if(!inline_reg(x, env, a) || !inline_reg(x, env, b) || !inline_reg(x, env, d)) return false;
                const TinyIv lhs = env->regs[b], rhs = env->regs[d];
                if(!inline_is(x, env, a, &lhs, &rhs, op == RBC_IS_NOT)) return false;
                break;
            }
            case RBC_NEG: {
                if(!inline_reg(x, env, a) || !inline_reg(x, env, b)) return false;
                const TinyIv value = env->regs[b];
                if(!inline_neg(x, env, a, &value)) return false;
                break;
            }
            case RBC_LOAD_ATTR: case RBC_LOAD_ATTR_IC: case RBC_LOAD_ATTR_OP_IC: case RBC_LOAD_ATTR_BRANCH_IC:
                if(!inline_reg(x, env, a) || !inline_load_attr(x, env, pc, inst)) return false;
                break;
            case RBC_STORE_ATTR: case RBC_STORE_ATTR_IC:
                if(!inline_store_attr(x, env, pc, inst)) return false;
                break;
            case RBC_LOAD_METHOD: case RBC_LOAD_METHOD_IC: case RBC_LOAD_METHOD_CALL_IC:
                if(!inline_load_method(x, env, pc, inst)) return false;
                break;
            case RBC_LOAD_GLOBAL: case RBC_LOAD_GLOBAL_IC: case RBC_LOAD_GLOBAL_CALL_IC:
            case RBC_LOAD_NONLOCAL: case RBC_LOAD_NONLOCAL_IC: case RBC_LOAD_NONLOCAL_CALL_IC:
                if(!inline_reg(x, env, a) || !inline_load_global(x, env, pc, inst)) return false;
                break;
            case RBC_CALL: case RBC_CALL_IC:
                if(!inline_reg(x, env, a)) return false;
                if(env->regs[a].kind == IV_BUILTIN) {
                    const int result = inline_builtin_call(x, env, depth, pc, inst);
                    if(result == INLINE_FAIL) return false;
                    if(result == INLINE_WALKED) return true;
                    break;
                }
                if(env->effects) return inline_reject(x, "call after heap writes");
                if(!inline_call(x, env, pc, inst)) return false;
                pc = 0;
                continue;
            case RBC_LOAD_SUBSCR: case RBC_LOAD_SUBSCR_OP: case RBC_LOAD_SUBSCR_BRANCH: {
                if(!inline_reg(x, env, a) || !inline_reg(x, env, b) || !inline_reg(x, env, d)) return false;
                const TinyIv list = env->regs[b], index = env->regs[d];
                bool forwarded = false;
                for(unsigned i = env->store_count; i-- > 0 && !forwarded;) {
                    const TinyInlineStore* store = &env->stores[i];
                    if(store->kind != STORE_LIST) continue;
                    if(store->target.id != list.id || store->index.id != index.id)
                        return inline_reject(x, "list read may alias a pending write");
                    env->regs[a] = store->value;
                    forwarded = true;
                }
                if(forwarded) break;
                TinyIv item;
                /* A profiled boolean toggle needs only one byte and a type
                 * guard, rather than a boxed copy followed by truth dispatch. */
                bool boolean = false;
                if(pc + 1 < rc->code.length) {
                    const RegBytecode next = c11__getitem(RegBytecode, &rc->code, pc + 1);
                    const RegProfileSite* site = RegProfile__site(rc, pc + 1);
                    uint32_t pair = 0;
                    boolean = RBC_OP(next) == RBC_NOT && RBC_B(next) == a && site != NULL &&
                              RegProfile__type_pair_confidence_16(&site->types, &pair) >= 0xC000u &&
                              (py_Type)(pair & 0xFFFFu) == tp_bool;
                }
                if(!inline_list_item(x, env, &list, &index, false) ||
                   !iv_new(x, env, boolean ? IV_BOOL : IV_TVAL, &item)) return false;
                if(boolean) {
                    struct sljit_jump* wrong_type = NULL;
                    if(IEMIT(x)) {
                        struct sljit_compiler* c = x->out->compiler;
                        sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0), offsetof(py_TValue, type));
                        wrong_type = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R1, 0, SLJIT_IMM, tp_bool);
                    }
                    if(!inline_guard(x, env, wrong_type)) return false;
                    if(IEMIT(x))
                        sljit_emit_op1(x->out->compiler, SLJIT_MOV_U8, item.loc, item.locw,
                                       SLJIT_MEM1(SLJIT_R0), offsetof(py_TValue, _bool));
                    env->regs[a] = item;
                    break;
                }
                if(IEMIT(x)) {
                    struct sljit_compiler* c = x->out->compiler;
                    for(size_t i = 0; i < sizeof(py_TValue); i += sizeof(uint64_t)) {
                        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0), (sljit_sw)i);
                        sljit_emit_op1(c, SLJIT_MOV, item.loc, item.locw + (sljit_sw)i, SLJIT_R1, 0);
                    }
                }
                env->regs[a] = item;
                break;
            }
            case RBC_STORE_SUBSCR: {
                if(!inline_reg(x, env, a) || !inline_reg(x, env, b) || !inline_reg(x, env, d)) return false;
                const TinyIv value = env->regs[a], list = env->regs[b], index = env->regs[d];
                if(!inline_can_store(x, env, &value) || !inline_list_item(x, env, &list, &index, true)) return false;
                if(env->effects) {
                    if(iv_may_reference(&value)) {
                        /* R0 = &list[index]: keep it while logging the list. */
                        TinyIv saved;
                        if(!iv_stack(x, env, 8, &saved)) return false;
                        if(IEMIT(x)) {
                            struct sljit_compiler* c = x->out->compiler;
                            sljit_s32 m;
                            sljit_sw mw;
                            sljit_emit_op1(c, SLJIT_MOV, saved.loc, saved.locw, SLJIT_R0, 0);
                            iv_mem(x, &list, offsetof(py_TValue, _obj), &m, &mw);
                            sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, m, mw);
                            emit_write_barrier(c, SLJIT_R0, SLJIT_R1);
                            sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, saved.loc, saved.locw);
                        }
                    }
                    if(IEMIT(x)) inline_store_value(x, &value, SLJIT_R0, 0); /* R0 = &list[index] */
                    break;
                }
                TinyInlineStore* store = &env->stores[env->store_count++];
                memset(store, 0, sizeof(*store));
                store->kind = STORE_LIST;
                store->target = list;
                store->index = index;
                store->value = value;
                break;
            }
            default:
                if(is_island_op(op) || op == RBC_TRUEDIV) {
                    const bool immediate = is_arith_i8(op) || is_compare_i8(op);
                    if(!inline_reg(x, env, a) || !inline_reg(x, env, b) || (!immediate && !inline_reg(x, env, d)))
                        return false;
                    const TinyIv lhs = env->regs[b];
                    TinyIv rhs;
                    if(immediate) {
                        if(!iv_const(x, env, IV_CONST_INT, (int8_t)d, 0, &rhs)) return false;
                    } else {
                        rhs = env->regs[d];
                    }
                    if(!inline_binary(x, env, pc, op, a, &lhs, &rhs)) return false;
                    break;
                }
                return inline_reject(x, "unsupported opcode");
        }
        pc += instruction_width(rc, pc);
    }
}

/* The LOAD_METHOD that produced this bound call's receiver, in the same block:
 * its cache holds the receiver's type and last shape. Only a hint; guards
 * still check it at run time. */
static void inline_receiver_hint(const TinyJitEmitter* out, int pc, unsigned a, TinyInlineCtx* x) {
    const RegCode* code = out->code;
    for(int p = pc - 1; p >= 0 && !out->entry[p + 1]; p--) {
        const RegBytecode inst = c11__getitem(RegBytecode, &code->code, p);
        const RegOpcode op = RBC_OP(inst);
        if((op == RBC_LOAD_METHOD || op == RBC_LOAD_METHOD_IC || op == RBC_LOAD_METHOD_CALL_IC) &&
           RBC_A(inst) == a) {
            const uint16_t index = site_cache_index(code, p);
            if(index == REG_IC_NONE || index >= (uint32_t)code->inline_caches.length) return;
            const RegInlineCache* cache = c11__at(RegInlineCache, &code->inline_caches, index);
            if(cache->kind == REG_IC_KIND_METHOD && cache->variant == REG_METHOD_CACHE_BIND_SELF &&
               cache->guard0 != 0) {
                x->hint_type = (py_Type)cache->type;
                x->hint_shape = cache->guard0;
            }
            return;
        }
        if(RBC_A(inst) == a || RBC_A(inst) == a + 1u) return; /* may rewrite the callee or receiver */
    }
}

static void inline_env_init(TinyInlineEnv* env, FuncDecl* decl, RegCode* rc) {
    memset(env, 0, sizeof(*env));
    memset(env->truth, -1, sizeof(env->truth));
    env->decl = decl;
    env->rc = rc;
    env->module.kind = MODULE_OUTER;
    for(int i = 0; i < decl->args.length; i++) {
        env->regs[i].kind = IV_ARG;
        env->regs[i].id = (uint8_t)i;
        env->regs[i].slot = (uint16_t)i;
    }
    env->next_id = (uint8_t)decl->args.length;
}

/* Direct numeric builtin calls need no Python frame or argument tuple. Select
 * only a profiled canonical callable, then check the live callable and call
 * shape before touching the destination. Mixed/user operands use the helper. */
static bool emit_numeric_builtin_call(TinyJitEmitter* out, RegBytecode inst, int pc) {
    const unsigned a = RBC_A(inst), argc = RBC_B(inst);
    if(RBC_C(inst) != 0 || (argc != 1 && argc != 2) || a + 2u + argc > (unsigned)out->code->nregs) return false;
    const RegProfileSite* site = RegProfile__site(out->code, pc);
    uintptr_t identity = 0;
    if(site == NULL || site->calls.first_count == 0 ||
       RegProfile__call_confidence_16(&site->calls, &identity) < 0xC000u) return false;
    py_CFunction builtin = NULL;
    FuncDecl* decl = NULL;
    if(argc == 1 && identity == (uintptr_t)tinypy_builtins_abs &&
       inline_canonical(tp_int, __abs__, tinypy_int__abs__) &&
       inline_canonical(tp_float, __abs__, tinypy_float__abs__)) {
        builtin = tinypy_builtins_abs;
    } else if(argc == 2) {
        const char* names[] = {"min", "max"};
        const py_CFunction functions[] = {tinypy_builtins_min, tinypy_builtins_max};
        for(unsigned k = 0; k < 2; k++) {
            py_ItemRef value = py_getdict(tinypy_current_vm->builtins, py_name(names[k]));
            if(value == NULL || value->type != tp_function || (uintptr_t)value->_obj != identity) continue;
            const Function* fn = py_touserdata((py_Ref)value);
            if(fn->cfunc != functions[k]) continue;
            builtin = functions[k];
            decl = fn->decl;
            break;
        }
    }
    if(builtin == NULL || (decl != NULL && !region_hold_decl(out, decl))) return false;

    const bool absolute = builtin == tinypy_builtins_abs, maximum = builtin == tinypy_builtins_max;
    struct sljit_compiler* c = out->compiler;
    TinyJumpList fails = {.arena = out->arena};
    bool ok = true;
    sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0), field_offset(a, offsetof(py_TValue, type)));
    ok &= jump_list_push(&fails, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM,
                                               absolute ? tp_nativefunc : tp_function));
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0), field_offset(a, offsetof(py_TValue, _obj)));
    if(!absolute) {
        ok &= jump_list_push(&fails, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_MEM1(SLJIT_R0),
                             offsetof(PyObject, flex) + offsetof(Function, decl), SLJIT_IMM, (sljit_sw)(uintptr_t)decl));
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_R0),
                       offsetof(PyObject, flex) + offsetof(Function, cfunc));
    }
    ok &= jump_list_push(&fails, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM,
                                               (sljit_sw)(uintptr_t)builtin));
    ok &= jump_list_push(&fails, sljit_emit_cmp(c, SLJIT_NOT_EQUAL | SLJIT_32,
                         SLJIT_MEM1(SLJIT_S0), field_offset(a + 1, offsetof(py_TValue, type)), SLJIT_IMM, tp_nil));
    /* Preserve CALL's collection safepoint and the generic stack limit. */
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S1), RUN_FIELD(vm));
    ok &= jump_list_push(&fails, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_MEM1(SLJIT_R0),
                                               offsetof(VM, trace_info.func), SLJIT_IMM, 0));
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0), offsetof(VM, heap.gc_counter));
    ok &= jump_list_push(&fails, sljit_emit_cmp(c, SLJIT_GREATER_EQUAL, SLJIT_R1, 0,
                                               SLJIT_MEM1(SLJIT_R0), offsetof(VM, heap.gc_threshold)));
    sljit_emit_op2(c, SLJIT_ADD, SLJIT_R1, 0, SLJIT_S0, 0, SLJIT_IMM,
                   (out->code->nregs + 2u + argc) * sizeof(py_TValue));
    ok &= jump_list_push(&fails, sljit_emit_cmp(c, SLJIT_GREATER, SLJIT_R1, 0,
                                               SLJIT_MEM1(SLJIT_R0), offsetof(VM, stack.end)));
    if(absolute) {
        ok &= jump_list_push(&fails, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_MEM1(SLJIT_R0),
                             offsetof(VM, type_version), SLJIT_IMM, (sljit_sw)tinypy_current_vm->type_version));
    }
    sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0), field_offset(a + 2, offsetof(py_TValue, type)));
    if(!absolute) {
        sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_S0),
                       field_offset(a + 3, offsetof(py_TValue, type)));
        ok &= jump_list_push(&fails, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_R1, 0));
    }
    struct sljit_jump* floating = sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, tp_float);
    ok &= jump_list_push(&fails, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, tp_int));
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0), field_offset(a + 2, offsetof(py_TValue, _i64)));
    struct sljit_jump* keep;
    if(absolute) {
        keep = sljit_emit_cmp(c, SLJIT_SIG_GREATER_EQUAL, SLJIT_R0, 0, SLJIT_IMM, 0);
        sljit_emit_op2(c, SLJIT_SUB | SLJIT_SET_OVERFLOW, SLJIT_R0, 0, SLJIT_IMM, 0, SLJIT_R0, 0);
        ok &= jump_list_push(&fails, sljit_emit_jump(c, SLJIT_OVERFLOW));
    } else {
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_S0), field_offset(a + 3, offsetof(py_TValue, _i64)));
        emit_select_int(c, maximum);
        keep = NULL;
    }
    struct sljit_label* integer_done = sljit_emit_label(c);
    emit_store_int(c, a, SLJIT_R0, 0);
    struct sljit_jump* done_int = sljit_emit_jump(c, SLJIT_JUMP);
    struct sljit_label* float_start = sljit_emit_label(c);
    sljit_emit_fop1(c, SLJIT_MOV_F64, SLJIT_FR0, 0, SLJIT_MEM1(SLJIT_S0), field_offset(a + 2, offsetof(py_TValue, _f64)));
    if(absolute) {
        sljit_emit_fop1(c, SLJIT_ABS_F64, SLJIT_FR0, 0, SLJIT_FR0, 0);
    } else {
        sljit_emit_fop1(c, SLJIT_MOV_F64, SLJIT_FR1, 0, SLJIT_MEM1(SLJIT_S0), field_offset(a + 3, offsetof(py_TValue, _f64)));
        emit_select_float(c, maximum);
    }
    struct sljit_label* float_done = sljit_emit_label(c);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_MEM1(SLJIT_S0), field_offset(a, 0), SLJIT_IMM, scalar_header_word(tp_float));
    sljit_emit_fop1(c, SLJIT_MOV_F64, SLJIT_MEM1(SLJIT_S0), field_offset(a, offsetof(py_TValue, _f64)), SLJIT_FR0, 0);
    struct sljit_jump* done_float = sljit_emit_jump(c, SLJIT_JUMP);
    ok &= jump_list_bind(&fails, sljit_emit_label(c));
    emit_helper_call(out, pc);
    struct sljit_label* done = sljit_emit_label(c);
    if(floating == NULL || (absolute && keep == NULL) || integer_done == NULL || done_int == NULL || float_start == NULL ||
       float_done == NULL || done_float == NULL || done == NULL) ok = false;
    if(ok) {
        sljit_set_label(floating, float_start);
        if(keep != NULL) sljit_set_label(keep, integer_done);
        sljit_set_label(done_int, done);
        sljit_set_label(done_float, done);
        jit_trace(NULL, "native %s at caller pc=%d", absolute ? "abs" : maximum ? "max" : "min", pc);
    } else {
        out->failed = true;
    }
    jump_list_free(&fails);
    return true;
}

/*
 * CALL[_IC] A, B, 0: specialize numeric builtins or, when the call cache names
 * a plain Python function, emit the callee's body inline. Guard the retained
 * FuncDecl, cached arity and tracing state. Anything else uses the call helper.
 * Returns false when the site does not qualify.
 */
static bool emit_trivial_call_untimed(TinyJitEmitter* out, RegBytecode inst, int pc);

static bool emit_trivial_call(TinyJitEmitter* out, RegBytecode inst, int pc) {
    const int64_t t0 = time_monotonic_ns();
    const bool done = emit_trivial_call_untimed(out, inst, pc);
    tinyjit_phase_ns[PHASE_INLINE] += time_monotonic_ns() - t0;
    return done;
}

static bool emit_trivial_call_untimed(TinyJitEmitter* out, RegBytecode inst, int pc) {
    if(emit_numeric_builtin_call(out, inst, pc)) return true;
    const RegCode* code = out->code;
    TinyJitCode* target = (TinyJitCode*)out->target;
    const unsigned a = RBC_A(inst), argc = RBC_B(inst);
    if(RBC_C(inst) != 0 || target == NULL || target->inlined_count >= TINYJIT_MAX_INLINED ||
       a + 1u >= code->nregs)
        return false;
    const uint16_t index = site_cache_index(code, pc);
    if(index == REG_IC_NONE || index >= (uint32_t)code->inline_caches.length) return false;
    const RegInlineCache* cache = c11__at(RegInlineCache, &code->inline_caches, index);
    if(cache->kind != REG_IC_KIND_CALL || cache->variant != REG_CALL_CACHE_PY_SIMPLE ||
       cache->argc != argc || cache->guard1 == 0)
        return false;
    FuncDecl* decl = (FuncDecl*)cache->guard1;
    if(decl->type != FuncType_SIMPLE || Memo__guards_calls(decl)) return false;
    bool bound;
    if(decl->args.length == (int)argc) bound = false;
    else if(decl->args.length == (int)argc + 1) bound = true;
    else return false;
    py_TValue result;
    const bool constant = trivial_callee_result(decl, &result);
    TinyInlineCtx x;
    memset(&x, 0, sizeof(x));
    x.fails.arena = out->arena;
    x.dones.arena = out->arena;
    x.decl = decl;
    x.rc = decl->regcode;
    x.dst = a;
    x.base = a + (bound ? 1u : 2u);
    x.stack_base = out->inline_stack_base;
    x.version = tinypy_current_vm->type_version;
    x.code = target;
    if(bound) inline_receiver_hint(out, pc, a, &x);
    TinyInlineEnv* env = NULL;
    if(!constant) {
        RegCode* rc = RegVM__ensure_code(decl);
        if(rc == NULL || rc->code.length > TINYJIT_INLINE_CODE || rc->nregs > TINYJIT_INLINE_REGS ||
           decl->args.length > TINYJIT_INLINE_REGS || out->inline_stack_size == 0)
            return false;
        x.rc = rc;
        env = inline_temp_env(&x, 0);
        if(env == NULL) {
            FrontendArena__destroy(&x.env_arena);
            return false;
        }
        inline_env_init(env, decl, rc);
        if(!inline_walk(&x, 0, env, 0) || x.max_stack > out->inline_stack_size ||
           target->inlined_count + 1u + x.nested_count > TINYJIT_MAX_INLINED) {
            jit_trace(decl, "not inlined at caller pc=%d: %s", pc,
                      x.reason != NULL ? x.reason : "scratch area or inlining budget exhausted");
            FrontendArena__destroy(&x.env_arena);
            return false;
        }
    }

    struct sljit_compiler* c = out->compiler;
    const sljit_sw fn = (sljit_sw)offsetof(PyObject, flex);
    bool ok = true;
    sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0),
                   field_offset(a, offsetof(py_TValue, type)));
    ok &= jump_list_push(&x.fails, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, tp_function));
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0),
                   field_offset(a, offsetof(py_TValue, _obj)));
    ok &= jump_list_push(&x.fails, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_MEM1(SLJIT_R0),
                                                  fn + (sljit_sw)offsetof(Function, decl),
                                                  SLJIT_IMM, (sljit_sw)(uintptr_t)decl));
    ok &= jump_list_push(&x.fails, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_MEM1(SLJIT_R0),
                                                  fn + (sljit_sw)offsetof(Function, cfunc), SLJIT_IMM, 0));
    sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0),
                   field_offset(a + 1, offsetof(py_TValue, type)));
    ok &= jump_list_push(&x.fails, sljit_emit_cmp(c, bound ? SLJIT_EQUAL : SLJIT_NOT_EQUAL, SLJIT_R0, 0,
                                                  SLJIT_IMM, tp_nil));
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S1), RUN_FIELD(vm));
    ok &= jump_list_push(&x.fails, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_MEM1(SLJIT_R0),
                                                  (sljit_sw)offsetof(VM, trace_info.func), SLJIT_IMM, 0));
    if(constant) {
        emit_template(c, a, &result);
        ok &= jump_list_push(&x.dones, sljit_emit_jump(c, SLJIT_JUMP));
    } else {
        /* Preserve CALL's GC safepoint, including Python debug callbacks. */
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0), offsetof(VM, heap.gc_counter));
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R2, 0, SLJIT_MEM1(SLJIT_R0), offsetof(VM, heap.gc_threshold));
        ok &= jump_list_push(&x.fails, sljit_emit_cmp(c, SLJIT_GREATER_EQUAL, SLJIT_R1, 0, SLJIT_R2, 0));
        /* Inlining must still respect the calls' recursion/value-stack limits,
         * nested inlined calls included. */
        sljit_emit_op1(c, SLJIT_MOV_S32, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0), offsetof(VM, recursion_depth));
        sljit_emit_op2(c, SLJIT_ADD, SLJIT_R1, 0, SLJIT_R1, 0, SLJIT_IMM, 1 + (sljit_sw)x.max_depth);
        sljit_emit_op1(c, SLJIT_MOV_S32, SLJIT_R2, 0, SLJIT_MEM1(SLJIT_R0), offsetof(VM, max_recursion_depth));
        ok &= jump_list_push(&x.fails, sljit_emit_cmp(c, SLJIT_SIG_GREATER_EQUAL, SLJIT_R1, 0, SLJIT_R2, 0));
        /* Resume stubs also store iterator state after the callee frame. */
        sljit_emit_op2(c, SLJIT_ADD, SLJIT_R1, 0, SLJIT_S0, 0, SLJIT_IMM,
                       (code->nregs + (bound ? 1 : 2) + x.rc->nregs + 2 * x.max_depth + x.max_frame_regs +
                        TINYJIT_INLINE_OBJECTS * TINYJIT_INLINE_OBJECT_SLOTS) *
                           sizeof(py_TValue));
        ok &= jump_list_push(&x.fails, sljit_emit_cmp(c, SLJIT_GREATER, SLJIT_R1, 0,
                                                      SLJIT_MEM1(SLJIT_R0), offsetof(VM, stack.end)));
#if TINYPY_ENABLE_WATCHDOG
        ok &= jump_list_push(&x.fails, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_MEM1(SLJIT_R0),
                                                      offsetof(VM, watchdog_info.max_reset_time), SLJIT_IMM, 0));
#endif
        if(ok) {
            x.out = out;
            x.visits = 0;
            x.max_stack = 0;
            inline_env_init(env, decl, x.rc);
            TinyJumpList* saved_sink = out->guard_sink;
            out->guard_sink = &x.fails;
            ok = inline_walk(&x, 0, env, 0);
            out->guard_sink = saved_sink;
            ok = ok && inline_emit_resumes(&x, (unsigned)code->nregs, bound, pc);
        }
        for(uint32_t i = 0; i < x.resume_count; i++) jump_list_free(&x.resumes[i].jumps);
    }
    struct sljit_label* slow = sljit_emit_label(c);
    ok = ok && !out->failed && jump_list_bind(&x.fails, slow);
    if(x.uses_cells) {
        /* A failed check may come from a changed module namespace: let the
         * inlined global reads follow it (the call itself uses the caches). */
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_IMM, (sljit_sw)(uintptr_t)target);
        sljit_emit_icall(c, SLJIT_CALL, SLJIT_ARGS1V(P), SLJIT_IMM, SLJIT_FUNC_ADDR(tinyjit_refresh_cells));
    }
    emit_helper_call(out, pc);
    ok = ok && jump_list_bind(&x.dones, sljit_emit_label(c));
    jump_list_free(&x.fails);
    jump_list_free(&x.dones);
    FrontendArena__destroy(&x.env_arena);
    if(!ok) {
        out->failed = true;
        return true;
    }
    TINYPY_INCREF(decl);
    target->inlined[target->inlined_count++] = decl;
    for(uint32_t i = 0; i < x.nested_count && target->inlined_count < TINYJIT_MAX_INLINED; i++) {
        TINYPY_INCREF(x.nested[i]);
        target->inlined[target->inlined_count++] = x.nested[i];
    }
    jit_trace(decl, "inlined at caller pc=%d (%u instructions expanded, %u nested callees)", pc,
              constant ? 0u : x.visits, x.nested_count);
    return true;
}

static sljit_sw SLJIT_FUNC tinyjit_iter_step(TinyJitRun* run, sljit_sw pc) {
    const int result = RegVM__jit_iter_next(run->vm, run->frame, run->code, (int32_t)pc);
    run->caches = (RegInlineCache*)run->code->inline_caches.data;
    run->type_version = run->vm->type_version;
    run->helper_calls++;
    return result;
}

/* Exact dict iterators need no VM work for keys, values, or fused items.
 * Return 3 to retry through the interpreter bridge when semantics need it. */
static sljit_sw SLJIT_FUNC tinyjit_dict_iter_step(TinyJitRun* run, sljit_sw pc, sljit_sw unpack) {
    const RegBytecode inst = c11__getitem(RegBytecode, &run->code->code, pc);
    const unsigned iterator_reg = RBC_A(inst);
    py_TValue* R = run->frame->locals;
    if(R[iterator_reg].type != tp_dict_iterator ||
       ((PyObject*)R[iterator_reg]._obj)->slots != 1)
        return 3;

    DictIterator* iter = py_touserdata(&R[iterator_reg]);
    if(iter->dict == NULL || memcmp(iter->dict, &iter->dict_backup, sizeof(Dict)) != 0)
        return 3;
    if(unpack ? iter->mode != 2 : (iter->mode != 0 && iter->mode != 1)) return 3;

    DictEntry* entry;
    do {
        if(iter->curr == iter->end) return 2;
        entry = iter->curr++;
    } while(py_isnil(&entry->key));

    if(unpack) {
        const RegBytecode next = c11__getitem(RegBytecode, &run->code->code, pc + 1);
        const unsigned dst = RBC_A(next);
        const py_TValue key = entry->key;
        const py_TValue value = entry->val;
        R[dst] = key;
        R[dst + 1u] = value;
    } else {
        R[iterator_reg + 1u] = iter->mode == 0 ? entry->key : entry->val;
    }
    return 1;
}

/* FOR_LIST/TUPLE/DICT/STR/GENERATOR/ARRAY2D A, sBx through RegVM__jit_iter_next(). */
static void emit_iter_helper(TinyJitEmitter* out, RegBytecode inst, int pc) {
    struct sljit_compiler* c = out->compiler;
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_S1, 0);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_IMM, (sljit_sw)pc);
    sljit_emit_icall(c, SLJIT_CALL, SLJIT_ARGS2(W, P, W), SLJIT_IMM,
                     SLJIT_FUNC_ADDR(tinyjit_iter_step));
    remember_target(out, sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, 0),
                    pc, TINYJIT_TARGET_ERROR);
    emit_conditionally_branch(out, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, 2,
                              pc, pc + RBC_SBX(inst));
}

/* Exact sequence iterators hold their owner in slot 0. Reload list data and
 * length on every step: Python code in the body may resize or clear the list. */
static void emit_sequence_iteration(TinyJitEmitter* out, RegBytecode inst, int pc) {
    struct sljit_compiler* c = out->compiler;
    const unsigned a = RBC_A(inst);
    const bool list = RBC_OP(inst) == RBC_FOR_LIST;
    const sljit_sw ud = offsetof(PyObject, flex) + sizeof(py_TValue);
    const sljit_sw index = ud + (list ? offsetof(list_iterator, index) : offsetof(tuple_iterator, index));
    sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0),
                   field_offset(a, offsetof(py_TValue, type)));
    struct sljit_jump* wrong_type = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0,
                                                   SLJIT_IMM, list ? tp_list_iterator : tp_tuple_iterator);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0),
                   field_offset(a, offsetof(py_TValue, _obj)));
    struct sljit_jump* wrong_slots = sljit_emit_cmp(c, SLJIT_NOT_EQUAL | SLJIT_32,
                                                    SLJIT_MEM1(SLJIT_R0), offsetof(PyObject, slots),
                                                    SLJIT_IMM, 1);
    sljit_emit_op1(c, SLJIT_MOV_S32, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0), index);
    if(list) {
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R2, 0, SLJIT_MEM1(SLJIT_R0), ud + offsetof(list_iterator, vec));
        sljit_emit_op1(c, SLJIT_MOV_S32, SLJIT_R3, 0, SLJIT_MEM1(SLJIT_R2), offsetof(List, length));
    } else {
        sljit_emit_op1(c, SLJIT_MOV_S32, SLJIT_R3, 0, SLJIT_MEM1(SLJIT_R0), ud + offsetof(tuple_iterator, length));
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R2, 0, SLJIT_MEM1(SLJIT_R0), ud + offsetof(tuple_iterator, p));
    }
    emit_conditionally_branch(out, SLJIT_SIG_GREATER_EQUAL, SLJIT_R1, 0, SLJIT_R3, 0,
                              pc, pc + RBC_SBX(inst));
    sljit_emit_op2(c, SLJIT_ADD32, SLJIT_MEM1(SLJIT_R0), index, SLJIT_R1, 0, SLJIT_IMM, 1);
    if(list) {
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_R1, 0);
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_R2, 0);
        if(!emit_list_value(out, a + 1u)) out->failed = true;
    } else {
        emit_value_index(c, SLJIT_R2, SLJIT_R2, 0, SLJIT_R1, 0);
        emit_load_value(c, a + 1, SLJIT_R2, 0);
    }
    struct sljit_jump* done = sljit_emit_jump(c, SLJIT_JUMP);
    struct sljit_label* slow = sljit_emit_label(c);
    if(wrong_type == NULL || wrong_slots == NULL || done == NULL || slow == NULL) {
        out->failed = true;
        return;
    }
    sljit_set_label(wrong_type, slow);
    sljit_set_label(wrong_slots, slow);
    emit_iter_helper(out, inst, pc);
    struct sljit_label* after = sljit_emit_label(c);
    if(after == NULL) { out->failed = true; return; }
    sljit_set_label(done, after);
}

/* ASCII characters fit in a TValue: advance an exact string iterator without
 * a VM call or allocation. The UTF-8 helper handles multibyte characters and
 * a changed iterator type, with the original index still intact. */
static void emit_string_iteration(TinyJitEmitter* out, RegBytecode inst, int pc) {
    struct sljit_compiler* c = out->compiler;
    const unsigned a = RBC_A(inst);
    const sljit_sw slot = offsetof(PyObject, flex);
    const sljit_sw index = slot + sizeof(py_TValue);
    sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0),
                   field_offset(a, offsetof(py_TValue, type)));
    struct sljit_jump* wrong_type = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0,
                                                   SLJIT_IMM, tp_str_iterator);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0),
                   field_offset(a, offsetof(py_TValue, _obj)));
    struct sljit_jump* wrong_slots = sljit_emit_cmp(c, SLJIT_NOT_EQUAL | SLJIT_32,
                                                    SLJIT_MEM1(SLJIT_R0), offsetof(PyObject, slots),
                                                    SLJIT_IMM, 1);
    sljit_emit_op1(c, SLJIT_MOV_S32, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0), index);
    sljit_emit_op2(c, SLJIT_ADD, SLJIT_R2, 0, SLJIT_R0, 0,
                   SLJIT_IMM, slot + offsetof(py_TValue, extra));
    sljit_emit_op1(c, SLJIT_MOV_U8, SLJIT_R3, 0, SLJIT_MEM1(SLJIT_R0),
                   slot + offsetof(py_TValue, is_ptr));
    struct sljit_jump* inline_string = sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R3, 0, SLJIT_IMM, 0);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R2, 0, SLJIT_MEM1(SLJIT_R0), slot + offsetof(py_TValue, _obj));
    sljit_emit_op2(c, SLJIT_ADD, SLJIT_R2, 0, SLJIT_R2, 0, SLJIT_IMM,
                   offsetof(PyObject, flex) + TINYPY_HEAP_STR_PREFIX);
    struct sljit_label* have_string = sljit_emit_label(c);
    if(inline_string == NULL || have_string == NULL) { out->failed = true; return; }
    sljit_set_label(inline_string, have_string);
    sljit_emit_op1(c, SLJIT_MOV_S32, SLJIT_R3, 0, SLJIT_MEM1(SLJIT_R2), offsetof(c11_string, size));
    emit_conditionally_branch(out, SLJIT_SIG_GREATER_EQUAL, SLJIT_R1, 0, SLJIT_R3, 0,
                              pc, pc + RBC_SBX(inst));
    sljit_emit_op2(c, SLJIT_ADD, SLJIT_R2, 0, SLJIT_R2, 0, SLJIT_R1, 0);
    sljit_emit_op1(c, SLJIT_MOV_U8, SLJIT_R3, 0, SLJIT_MEM1(SLJIT_R2), offsetof(c11_string, data));
    struct sljit_jump* unicode = sljit_emit_cmp(c, SLJIT_GREATER_EQUAL, SLJIT_R3, 0, SLJIT_IMM, 128);
    sljit_emit_op2(c, SLJIT_ADD32, SLJIT_MEM1(SLJIT_R0), index, SLJIT_R1, 0, SLJIT_IMM, 1);
    py_TValue character = {0};
    character.type = tp_str;
    character.extra = 1;
    uint64_t header;
    memcpy(&header, &character, sizeof(header));
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_MEM1(SLJIT_S0), field_offset(a + 1, 0), SLJIT_IMM, (sljit_sw)header);
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_MEM1(SLJIT_S0), field_offset(a + 1, offsetof(py_TValue, _chars)), SLJIT_IMM, 0);
    sljit_emit_op1(c, SLJIT_MOV_U8, SLJIT_MEM1(SLJIT_S0), field_offset(a + 1, offsetof(py_TValue, _chars)), SLJIT_R3, 0);
#else
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_MEM1(SLJIT_S0), field_offset(a + 1, offsetof(py_TValue, _chars)), SLJIT_R3, 0);
#endif
    struct sljit_jump* done = sljit_emit_jump(c, SLJIT_JUMP);
    struct sljit_label* slow = sljit_emit_label(c);
    if(wrong_type == NULL || wrong_slots == NULL || unicode == NULL || done == NULL || slow == NULL) {
        out->failed = true;
        return;
    }
    sljit_set_label(wrong_type, slow);
    sljit_set_label(wrong_slots, slow);
    sljit_set_label(unicode, slow);
    emit_iter_helper(out, inst, pc);
    struct sljit_label* after = sljit_emit_label(c);
    if(after == NULL) { out->failed = true; return; }
    sljit_set_label(done, after);
}

static sljit_sw SLJIT_FUNC tinyjit_iter_unpack_step(TinyJitRun* run, sljit_sw pc) {
    const int result = RegVM__jit_iter_next_unpack(run->vm, run->frame, run->code, (int32_t)pc);
    helper_step_done(run, pc);
    return result;
}

/* FOR_* A then an unpack of A + 1 in the same block: one fused helper. */
static int iter_unpack_offset(const TinyJitEmitter* out, int pc) {
    const RegCode* code = out->code;
    const int offset = RegCode__iter_unpack_offset(code, pc);
    if(offset == 0 || out->entry == NULL) return 0;
    if(offset > 1) {
        if(out->ea->virtual_count != 0 || pc + offset + 1 >= code->code.length ||
           (out->covered != NULL && out->covered[pc + offset + 1])) return 0;
        for(int p = pc + 1; p <= pc + offset; p++) {
            if(out->entry[p] || (out->covered != NULL && out->covered[p]) ||
               (out->ea->materialize != NULL && out->ea->materialize[p])) return 0;
        }
    }
    /* The unpack may be a helper or a native site; virtual (scalar-replaced)
     * sites keep their own handling. */
    if(out->entry[pc + offset] ||
       (out->kind[pc + offset] != TINYJIT_SITE_HELPER && out->kind[pc + offset] != TINYJIT_SITE_NATIVE) ||
       (out->ea->materialize != NULL && out->ea->materialize[pc + offset]))
        return 0;
    return offset;
}

static void bind_local(TinyJitEmitter* out, struct sljit_jump* jump, struct sljit_label* label);

/* A jump for the fused emitters' own fallback (bound by bind_local_misses). */
static void local_miss(TinyJitEmitter* out, struct sljit_jump* jump, int pc) {
    (void)pc;
    if(jump == NULL || out->local_miss_count >= (int)(sizeof(out->local_miss) / sizeof(out->local_miss[0]))) {
        out->failed = true;
        return;
    }
    out->local_miss[out->local_miss_count++] = jump;
}

static void bind_local_misses(TinyJitEmitter* out, struct sljit_label* label) {
    if(label == NULL) { out->failed = true; return; }
    for(int i = 0; i < out->local_miss_count; i++) sljit_set_label(out->local_miss[i], label);
    out->local_miss_count = 0;
}

static void emit_iter_unpack_helper(TinyJitEmitter* out, RegBytecode inst, int pc);

/*
 * `for (a, b, c) in sequence` with the UNPACK_SEQUENCE right after the
 * FOR_UNPACK: when the iterator is an exact list iterator over a list of
 * values and the next item is a tuple, or a list of values, of the expected
 * length, advance in place and copy the fields straight into the targets.
 * Every check runs before the index moves, so the helper fallback (any other
 * iterator, item or storage kind, and the errors) still sees the step intact.
 */
static void emit_iter_unpack_native(TinyJitEmitter* out, RegBytecode inst, int pc, RegBytecode unpack) {
    struct sljit_compiler* c = out->compiler;
    const unsigned a = RBC_A(inst), dst = RBC_A(unpack), count = RBC_C(unpack);
    const sljit_sw ud = offsetof(PyObject, flex) + sizeof(py_TValue);
    const sljit_sw index = ud + offsetof(list_iterator, index);
    const sljit_sw flex = offsetof(PyObject, flex);
    out->local_miss_count = 0;
    sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0), field_offset(a, offsetof(py_TValue, type)));
    local_miss(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, tp_list_iterator), pc);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0), field_offset(a, offsetof(py_TValue, _obj)));
    local_miss(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL | SLJIT_32, SLJIT_MEM1(SLJIT_R0), offsetof(PyObject, slots),
                                   SLJIT_IMM, 1), pc);
    sljit_emit_op1(c, SLJIT_MOV_S32, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0), index);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R2, 0, SLJIT_MEM1(SLJIT_R0), ud + offsetof(list_iterator, vec));
    sljit_emit_op1(c, SLJIT_MOV_S32, SLJIT_R3, 0, SLJIT_MEM1(SLJIT_R2), offsetof(List, length));
    emit_conditionally_branch(out, SLJIT_SIG_GREATER_EQUAL, SLJIT_R1, 0, SLJIT_R3, 0, pc, pc + RBC_SBX(inst));
    sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R3, 0, SLJIT_MEM1(SLJIT_R2), offsetof(List, item_type));
    local_miss(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R3, 0, SLJIT_IMM, 0), pc);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R2, 0, SLJIT_MEM1(SLJIT_R2), offsetof(List, data));
    emit_value_index(c, SLJIT_R2, SLJIT_R2, 0, SLJIT_R1, 0); /* R2 = &item */
    /* the loop variable R[a + 1] = item, as the interpreter leaves it */
    for(size_t i = 0; i < sizeof(py_TValue); i += sizeof(uint64_t)) {
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R3, 0, SLJIT_MEM1(SLJIT_R2), (sljit_sw)i);
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_MEM1(SLJIT_S0), field_offset(a + 1, i), SLJIT_R3, 0);
    }
    /* R3 = the item's fields: a tuple's slots or a general list's values, `count` of them */
    sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R4, 0, SLJIT_MEM1(SLJIT_R2), offsetof(py_TValue, type));
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R3, 0, SLJIT_MEM1(SLJIT_R2), offsetof(py_TValue, _obj));
    struct sljit_jump* tuple = sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R4, 0, SLJIT_IMM, tp_tuple);
    local_miss(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R4, 0, SLJIT_IMM, tp_list), pc);
    sljit_emit_op1(c, SLJIT_MOV_S32, SLJIT_R4, 0, SLJIT_MEM1(SLJIT_R3), flex + offsetof(List, length));
    local_miss(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R4, 0, SLJIT_IMM, count), pc);
    sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R4, 0, SLJIT_MEM1(SLJIT_R3), flex + offsetof(List, item_type));
    local_miss(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R4, 0, SLJIT_IMM, 0), pc);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R3, 0, SLJIT_MEM1(SLJIT_R3), flex + offsetof(List, data));
    struct sljit_jump* fields = sljit_emit_jump(c, SLJIT_JUMP);
    bind_local(out, tuple, sljit_emit_label(c));
    sljit_emit_op1(c, SLJIT_MOV_S32, SLJIT_R4, 0, SLJIT_MEM1(SLJIT_R3), offsetof(PyObject, slots));
    local_miss(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R4, 0, SLJIT_IMM, count), pc);
    sljit_emit_op2(c, SLJIT_ADD, SLJIT_R3, 0, SLJIT_R3, 0, SLJIT_IMM, flex);
    bind_local(out, fields, sljit_emit_label(c));
    /* everything checked: advance, then copy (emit_load_value scratches R0) */
    sljit_emit_op2(c, SLJIT_ADD32, SLJIT_MEM1(SLJIT_R0), index, SLJIT_R1, 0, SLJIT_IMM, 1);
    for(unsigned i = 0; i < count; i++)
        emit_load_value(c, dst + i, SLJIT_R3, (sljit_sw)(i * sizeof(py_TValue)));
    struct sljit_jump* done = sljit_emit_jump(c, SLJIT_JUMP);
    bind_local_misses(out, sljit_emit_label(c));
    emit_iter_unpack_helper(out, inst, pc);
    bind_local(out, done, sljit_emit_label(c));
}

/* POW with two floats: dmath_pow straight from native code (the same
 * function the builtin uses); anything else runs the generic helper. */
static void emit_pow_float(TinyJitEmitter* out, RegBytecode inst, int pc) {
    struct sljit_compiler* c = out->compiler;
    if(!tinypy_number_pow_native()) {
        emit_helper_call(out, pc);
        return;
    }
    out->local_miss_count = 0;
    local_miss(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_MEM1(SLJIT_S1), RUN_FIELD(type_version),
                                   SLJIT_IMM, (sljit_sw)tinypy_current_vm->type_version), pc);
    sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0),
                   field_offset(RBC_B(inst), offsetof(py_TValue, type)));
    local_miss(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, tp_float), pc);
    sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0),
                   field_offset(RBC_C(inst), offsetof(py_TValue, type)));
    local_miss(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, tp_float), pc);
    sljit_emit_fop1(c, SLJIT_MOV_F64, SLJIT_FR0, 0, SLJIT_MEM1(SLJIT_S0),
                    field_offset(RBC_B(inst), offsetof(py_TValue, _f64)));
    sljit_emit_fop1(c, SLJIT_MOV_F64, SLJIT_FR1, 0, SLJIT_MEM1(SLJIT_S0),
                    field_offset(RBC_C(inst), offsetof(py_TValue, _f64)));
    sljit_emit_icall(c, SLJIT_CALL, SLJIT_ARGS2(F64, F64, F64), SLJIT_IMM, SLJIT_FUNC_ADDR(tinyjit_float_pow));
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_MEM1(SLJIT_S0), field_offset(RBC_A(inst), 0),
                   SLJIT_IMM, scalar_header_word(tp_float));
    sljit_emit_fop1(c, SLJIT_MOV_F64, SLJIT_MEM1(SLJIT_S0),
                    field_offset(RBC_A(inst), offsetof(py_TValue, _f64)), SLJIT_FR0, 0);
    struct sljit_jump* done = sljit_emit_jump(c, SLJIT_JUMP);
    bind_local_misses(out, sljit_emit_label(c));
    emit_helper_call(out, pc);
    bind_local(out, done, sljit_emit_label(c));
}

static void emit_iter_unpack_helper(TinyJitEmitter* out, RegBytecode inst, int pc) {
    struct sljit_compiler* c = out->compiler;
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_S1, 0);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_IMM, (sljit_sw)pc);
    sljit_emit_icall(c, SLJIT_CALL, SLJIT_ARGS2(W, P, W), SLJIT_IMM,
                     SLJIT_FUNC_ADDR(tinyjit_iter_unpack_step));
    remember_target(out, sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, 0),
                    pc, TINYJIT_TARGET_ERROR);
    remember(out, sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, 3), pc + 1, true);
    remember(out, sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, 4),
             pc + RBC_SBX(inst), true);
    emit_conditionally_branch(out, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, 2,
                              pc, pc + RBC_SBX(inst));
}

static void emit_dict_iter_step(TinyJitEmitter* out, RegBytecode inst, int pc, bool unpack) {
    struct sljit_compiler* c = out->compiler;
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_S1, 0);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_IMM, (sljit_sw)pc);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R2, 0, SLJIT_IMM, unpack ? 1 : 0);
    sljit_emit_icall(c, SLJIT_CALL, SLJIT_ARGS3(W, P, W, W), SLJIT_IMM,
                     SLJIT_FUNC_ADDR(tinyjit_dict_iter_step));

    struct sljit_jump* fallback = sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, 3);
    emit_conditionally_branch(out, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, 2,
                              pc, pc + RBC_SBX(inst));
    struct sljit_jump* done = sljit_emit_jump(c, SLJIT_JUMP);
    struct sljit_label* slow = sljit_emit_label(c);
    if(fallback == NULL || done == NULL || slow == NULL) {
        out->failed = true;
        return;
    }
    sljit_set_label(fallback, slow);
    if(unpack) emit_iter_unpack_helper(out, inst, pc);
    else emit_iter_helper(out, inst, pc);
    struct sljit_label* after = sljit_emit_label(c);
    if(after == NULL) { out->failed = true; return; }
    sljit_set_label(done, after);
}

static void release_inlined(TinyJitCode* code) {
    uint32_t count = code->inlined_count;
    code->inlined_count = 0;
    for(uint32_t i = 0; i < count; i++) TINYPY_DECREF(code->inlined[i]);
}

/*
 * helper(run, pc, step); a false result leaves through the error exit of `pc`.
 * Only S0/S1/S2 survive the call, which is all native code keeps outside islands.
 */
/*
 * GET_ITER of an exact list (the caller checked the type): the list iterator
 * as tinypy_list__iter__ makes it, allocated straight from the heap. No
 * dispatch, method lookup, call or thread-local lookup: in nbody the two
 * iterators per outer iteration were a fifth of the run through the generic
 * helper. Allocation never collects (collections run at safepoints), so the
 * frame registers stay put across it.
 */
static sljit_sw SLJIT_FUNC tinyjit_list_iter(TinyJitRun* run, sljit_sw a, sljit_sw b) {
    py_TValue* R = run->frame->locals;
    PyObject* obj = ManagedHeap__gcnew(&run->vm->heap, tp_list_iterator, 1, sizeof(list_iterator));
    list_iterator* ud = PyObject__userdata(obj);
    ud->vec = &((List*)py_touserdata(&R[b]))->vector;
    ud->index = 0;
    PyObject__write_barrier_value(obj, &R[b]);
    PyObject__slots(obj)[0] = R[b];
    R[a].type = tp_list_iterator;
    R[a].is_ptr = true;
    R[a]._obj = obj;
    return 1;
}

static void emit_helper_call(TinyJitEmitter* out, int pc);

/* GET_ITER: an exact list takes tinyjit_list_iter, anything else the generic helper. */
static void emit_get_iter(TinyJitEmitter* out, RegBytecode inst, int pc) {
    struct sljit_compiler* c = out->compiler;
    const unsigned a = RBC_A(inst), b = RBC_B(inst);
    sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0), field_offset(b, offsetof(py_TValue, type)));
    struct sljit_jump* other = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, (sljit_sw)tp_list);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_S1, 0);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_IMM, (sljit_sw)a);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R2, 0, SLJIT_IMM, (sljit_sw)b);
    sljit_emit_icall(c, SLJIT_CALL, SLJIT_ARGS3(W, P, W, W), SLJIT_IMM, SLJIT_FUNC_ADDR(tinyjit_list_iter));
    struct sljit_jump* done = sljit_emit_jump(c, SLJIT_JUMP);
    struct sljit_label* generic = sljit_emit_label(c);
    emit_helper_call(out, pc);
    struct sljit_label* after = sljit_emit_label(c);
    if(other == NULL || done == NULL || generic == NULL || after == NULL) {
        out->failed = true;
        return;
    }
    sljit_set_label(other, generic);
    sljit_set_label(done, after);
}

static void emit_helper_call(TinyJitEmitter* out, int pc) {
    struct sljit_compiler* c = out->compiler;
    const RegJitStepFn step =
        RegVM__jit_step_fn(RBC_OP(c11__getitem(RegBytecode, &out->code->code, pc)));
    if(step == NULL) {
        out->failed = true;
        return;
    }
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_S1, 0);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_IMM, (sljit_sw)pc);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R2, 0, SLJIT_IMM, (sljit_sw)(uintptr_t)step);
    const RegOpcode op = RBC_OP(c11__getitem(RegBytecode, &out->code->code, pc));
    sljit_emit_icall(c, SLJIT_CALL, SLJIT_ARGS3(W, P, W, P), SLJIT_IMM,
                     (op == RBC_CALL || op == RBC_CALL_IC) ? SLJIT_FUNC_ADDR(tinyjit_call)
                                                         : SLJIT_FUNC_ADDR(tinyjit_helper_step));
    remember_target(out, sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, 0),
                    pc, TINYJIT_TARGET_ERROR);
}

/* Unlike binary arithmetic, RegVM always dispatches __neg__, including for
 * exact int/float values. Check the canonical methods at compilation and the
 * type version at execution, so monkeypatching retains that behavior. Both
 * numeric types have native paths without needing monomorphic feedback. */
static void emit_neg(TinyJitEmitter* out, RegBytecode inst, int pc) {
    struct sljit_compiler* c = out->compiler;
    const unsigned dst = RBC_A(inst), src = RBC_B(inst);
    py_ItemRef int_method = tinypy_tpfindmagic(tinypy_typeinfo(tp_int), __neg__);
    py_ItemRef float_method = tinypy_tpfindmagic(tinypy_typeinfo(tp_float), __neg__);
    const bool native_int = int_method != NULL && int_method->type == tp_nativefunc &&
                            int_method->_cfunc == tinypy_int__neg__;
    const bool native_float = float_method != NULL && float_method->type == tp_nativefunc &&
                              float_method->_cfunc == tinypy_float__neg__;
    if(!native_int && !native_float) {
        emit_helper_call(out, pc);
        return;
    }
    struct sljit_jump* fail[3];
    int fail_count = 0;
    struct sljit_jump* done[2];
    int done_count = 0;
    fail[fail_count++] = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_MEM1(SLJIT_S1),
                                       RUN_FIELD(type_version), SLJIT_IMM,
                                       (sljit_sw)tinypy_current_vm->type_version);
    sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0),
                   field_offset(src, offsetof(py_TValue, type)));
    if(native_int) {
        struct sljit_jump* other = sljit_emit_cmp(c, SLJIT_NOT_EQUAL,
                                                  SLJIT_R0, 0, SLJIT_IMM, tp_int);
        emit_load_int(c, src, SLJIT_R1);
        sljit_emit_op2(c, SLJIT_SUB | SLJIT_SET_OVERFLOW, SLJIT_R1, 0,
                       SLJIT_IMM, 0, SLJIT_R1, 0);
        /* Preserve the interpreter's INT64_MIN behavior without committing a
         * partial destination, including when dst aliases src. */
        fail[fail_count++] = sljit_emit_jump(c, SLJIT_OVERFLOW);
        emit_store_int(c, dst, SLJIT_R1, 0);
        done[done_count++] = sljit_emit_jump(c, SLJIT_JUMP);
        struct sljit_label* next = sljit_emit_label(c);
        if(other == NULL || next == NULL) { out->failed = true; return; }
        sljit_set_label(other, next);
    }
    if(native_float) {
        fail[fail_count++] = sljit_emit_cmp(c, SLJIT_NOT_EQUAL,
                                           SLJIT_R0, 0, SLJIT_IMM, tp_float);
        /* Sign negation, not 0.0 - x: preserve signed zero and NaNs. Load
         * before storing so an in-place negation is safe as well. */
        sljit_emit_fop1(c, SLJIT_NEG_F64, SLJIT_FR0, 0, SLJIT_MEM1(SLJIT_S0),
                        field_offset(src, offsetof(py_TValue, _f64)));
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_MEM1(SLJIT_S0), field_offset(dst, 0),
                       SLJIT_IMM, scalar_header_word(tp_float));
        sljit_emit_fop1(c, SLJIT_MOV_F64, SLJIT_MEM1(SLJIT_S0),
                        field_offset(dst, offsetof(py_TValue, _f64)), SLJIT_FR0, 0);
        done[done_count++] = sljit_emit_jump(c, SLJIT_JUMP);
    }
    struct sljit_label* slow = sljit_emit_label(c);
    if(slow == NULL) { out->failed = true; return; }
    for(int i = 0; i < fail_count; i++) {
        if(fail[i] == NULL) { out->failed = true; return; }
        sljit_set_label(fail[i], slow);
    }
    emit_helper_call(out, pc);
    struct sljit_label* after = sljit_emit_label(c);
    if(after == NULL) { out->failed = true; return; }
    for(int i = 0; i < done_count; i++) {
        if(done[i] == NULL) { out->failed = true; return; }
        sljit_set_label(done[i], after);
    }
}

static void bind_local(TinyJitEmitter* out, struct sljit_jump* jump, struct sljit_label* label) {
    if(jump == NULL || label == NULL) out->failed = true;
    else sljit_set_label(jump, label);
}

static void emit_invert(TinyJitEmitter* out, RegBytecode inst, int pc) {
    struct sljit_compiler* c = out->compiler;
    sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0),
                   field_offset(RBC_B(inst), offsetof(py_TValue, type)));
    ic_miss(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, tp_int), pc);
    emit_load_int(c, RBC_B(inst), SLJIT_R0);
    sljit_emit_op2(c, SLJIT_XOR, SLJIT_R0, 0, SLJIT_R0, 0, SLJIT_IMM, -1);
    emit_store_int(c, RBC_A(inst), SLJIT_R0, 0);
}

/* Exact sequence unpacking has no callbacks or allocation. Keep the data
 * pointer in R2 before writing destinations, including an alias of src. */
/*
 * Unpack the tuple or list in R[src] into R[dst .. dst+count): a tuple's
 * slots, a general list's values, or a compact int/float list's payloads
 * boxed on the way (the header word is the item type). Anything else (a
 * length mismatch, a bool list, another type) takes `miss` (the interpreter
 * raises there). Uses R0, R1 and R2; `miss` jumps are reported through
 * `on_miss`, so callers choose between an IC miss and a fused fallback.
 */
static void emit_unpack_into(TinyJitEmitter* out, unsigned src, unsigned dst, unsigned count,
                             void (*on_miss)(TinyJitEmitter*, struct sljit_jump*, int), int pc) {
    struct sljit_compiler* c = out->compiler;
    sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0),
                   field_offset(src, offsetof(py_TValue, type)));
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R2, 0, SLJIT_MEM1(SLJIT_S0),
                   field_offset(src, offsetof(py_TValue, _obj)));
    struct sljit_jump* tuple = sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, tp_tuple);
    on_miss(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, tp_list), pc);
    sljit_emit_op1(c, SLJIT_MOV_S32, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_R2),
                   offsetof(PyObject, flex) + offsetof(List, length));
    on_miss(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, count), pc);
    sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R2),
                   offsetof(PyObject, flex) + offsetof(List, item_type));
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R2, 0, SLJIT_MEM1(SLJIT_R2),
                   offsetof(PyObject, flex) + offsetof(List, data));
    struct sljit_jump* general = sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R1, 0, SLJIT_IMM, 0);
    /* compact: ints or floats, 8 bytes each; a bool list is left to the interpreter */
    on_miss(out, sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R1, 0, SLJIT_IMM, tp_bool), pc);
    for(unsigned i = 0; i < count; i++) {
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_MEM1(SLJIT_S0), field_offset(dst + i, 0), SLJIT_R1, 0);
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_R2), (sljit_sw)(i * sizeof(uint64_t)));
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_MEM1(SLJIT_S0),
                       field_offset(dst + i, offsetof(py_TValue, _i64)), SLJIT_R0, 0);
    }
    struct sljit_jump* done = sljit_emit_jump(c, SLJIT_JUMP);
    bind_local(out, tuple, sljit_emit_label(c));
    sljit_emit_op1(c, SLJIT_MOV_S32, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_R2), offsetof(PyObject, slots));
    on_miss(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, count), pc);
    sljit_emit_op2(c, SLJIT_ADD, SLJIT_R2, 0, SLJIT_R2, 0, SLJIT_IMM, offsetof(PyObject, flex));
    bind_local(out, general, sljit_emit_label(c));
    for(unsigned i = 0; i < count; i++)
        emit_load_value(c, dst + i, SLJIT_R2, i * sizeof(py_TValue));
    bind_local(out, done, sljit_emit_label(c));
}

static void emit_unpack(TinyJitEmitter* out, RegBytecode inst, int pc) {
    emit_unpack_into(out, RBC_B(inst), RBC_A(inst), RBC_C(inst), ic_miss, pc);
}

/* The opcode deliberately bypasses list.append method lookup, just as RegVM
 * does. Only buffer growth needs a helper; no GC allocation occurs here. */
/*
 * LIST_APPEND A, B in place: R[B] goes to the end of list R[A] when it has
 * room, into general storage (TValue) or, when the list is compact (an int
 * or float list) and the value is of its type, as its 8-byte payload. The
 * first append (an empty list) chooses the format, and bool storage (one
 * byte per item) is rarer: both stay in the runtime helper.
 */
static void emit_list_append(TinyJitEmitter* out, RegBytecode inst, int pc) {
    struct sljit_compiler* c = out->compiler;
    sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0),
                   field_offset(RBC_A(inst), offsetof(py_TValue, type)));
    ic_miss(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, tp_list), pc);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R3, 0, SLJIT_MEM1(SLJIT_S0),
                   field_offset(RBC_A(inst), offsetof(py_TValue, _obj)));
    const sljit_sw base = offsetof(PyObject, flex);
    sljit_emit_op1(c, SLJIT_MOV_S32, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R3), base + offsetof(List, length));
    ic_miss(out, sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R1, 0, SLJIT_IMM, 0), pc);
    sljit_emit_op1(c, SLJIT_MOV_S32, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_R3), base + offsetof(List, capacity));
    ic_miss(out, sljit_emit_cmp(c, SLJIT_GREATER_EQUAL, SLJIT_R1, 0, SLJIT_R0, 0), pc);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R2, 0, SLJIT_MEM1(SLJIT_R3), base + offsetof(List, data));
    sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_R3), base + offsetof(List, item_type));
    struct sljit_jump* compact = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, 0);
    /* General storage: a TValue, with the barrier for a heap reference. */
    emit_write_barrier_for(c, SLJIT_R3, SLJIT_R0, RBC_B(inst));
    emit_value_index(c, SLJIT_R2, SLJIT_R2, 0, SLJIT_R1, 0);
    emit_store_value(c, SLJIT_R2, 0, RBC_B(inst));
    struct sljit_jump* stored = sljit_emit_jump(c, SLJIT_JUMP);
    /* Compact int/float storage: the value must be exactly of the item type. */
    bind_local(out, compact, sljit_emit_label(c));
    ic_miss(out, sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, tp_bool), pc);
    sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R4, 0, SLJIT_MEM1(SLJIT_S0),
                   field_offset(RBC_B(inst), offsetof(py_TValue, type)));
    ic_miss(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R4, 0, SLJIT_R0, 0), pc);
    sljit_emit_op2_shift(c, SLJIT_ADD | SLJIT_SHL_IMM, SLJIT_R2, 0, SLJIT_R2, 0, SLJIT_R1, 0, 3);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0),
                   field_offset(RBC_B(inst), offsetof(py_TValue, _i64)));
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_MEM1(SLJIT_R2), 0, SLJIT_R0, 0);
    bind_local(out, stored, sljit_emit_label(c));
    sljit_emit_op2(c, SLJIT_ADD, SLJIT_R1, 0, SLJIT_R1, 0, SLJIT_IMM, 1);
    sljit_emit_op1(c, SLJIT_MOV32, SLJIT_MEM1(SLJIT_R3), base + offsetof(List, length), SLJIT_R1, 0);
}

/* Integer keys use their exact payload as hash. All probes and capacity
 * checks precede mutation. Tombstones, growth and equal-hash non-int keys go
 * through Dict__set, which owns compaction and Python equality callbacks. */
static void emit_dict_add_width(TinyJitEmitter* out, RegBytecode inst, int pc, bool narrow) {
    struct sljit_compiler* c = out->compiler;
    const sljit_s32 index_mov = narrow ? SLJIT_MOV_U16 : SLJIT_MOV_U32;
    const sljit_sw empty = narrow ? UINT16_MAX : (sljit_sw)UINT32_MAX;
    const sljit_sw entries = offsetof(Dict, entries);
    /* R6=dict, R1=hash, R2=mask, R3=probe, R4=index address, R5=entry. */
    struct sljit_label* probe = sljit_emit_label(c);
    sljit_emit_op2(c, SLJIT_SHL, SLJIT_R4, 0, SLJIT_R3, 0, SLJIT_IMM, narrow ? 1 : 2);
    sljit_emit_op2(c, SLJIT_ADD, SLJIT_R4, 0, SLJIT_R4, 0,
                   SLJIT_MEM1(SLJIT_R6), offsetof(Dict, indices));
    sljit_emit_op1(c, index_mov, SLJIT_R7, 0, SLJIT_MEM1(SLJIT_R4), 0);
    struct sljit_jump* insert = sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R7, 0, SLJIT_IMM, empty);
    ic_miss(out, sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R7, 0, SLJIT_IMM, empty - 1), pc);
    sljit_emit_op2(c, SLJIT_MUL, SLJIT_R5, 0, SLJIT_R7, 0, SLJIT_IMM, sizeof(DictEntry));
    sljit_emit_op2(c, SLJIT_ADD, SLJIT_R5, 0, SLJIT_R5, 0,
                   SLJIT_MEM1(SLJIT_R6), entries + offsetof(c11_vector, data));
    struct sljit_jump* collision = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R1, 0,
                                                  SLJIT_MEM1(SLJIT_R5), offsetof(DictEntry, hash));
    sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_R5),
                   offsetof(DictEntry, key) + offsetof(py_TValue, type));
    ic_miss(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, tp_int), pc);
    emit_store_value(c, SLJIT_R5, offsetof(DictEntry, val), RBC_C(inst));
    struct sljit_jump* updated = sljit_emit_jump(c, SLJIT_JUMP);
    bind_local(out, collision, sljit_emit_label(c));
    sljit_emit_op2(c, SLJIT_ADD, SLJIT_R3, 0, SLJIT_R3, 0, SLJIT_IMM, 1);
    sljit_emit_op2(c, SLJIT_AND, SLJIT_R3, 0, SLJIT_R3, 0, SLJIT_R2, 0);
    bind_local(out, sljit_emit_jump(c, SLJIT_JUMP), probe);
    bind_local(out, insert, sljit_emit_label(c));
    sljit_emit_op1(c, SLJIT_MOV_S32, SLJIT_R7, 0, SLJIT_MEM1(SLJIT_R6),
                   entries + offsetof(c11_vector, length));
    sljit_emit_op1(c, SLJIT_MOV_S32, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_R6),
                   entries + offsetof(c11_vector, capacity));
    ic_miss(out, sljit_emit_cmp(c, SLJIT_GREATER_EQUAL, SLJIT_R7, 0, SLJIT_R0, 0), pc);
    /* Conservative integer equivalents of the runtime's 0.4/0.5 load limits. */
    sljit_emit_op2(c, SLJIT_ADD, SLJIT_R0, 0, SLJIT_R7, 0, SLJIT_IMM, 1);
    sljit_emit_op2(c, SLJIT_MUL, SLJIT_R0, 0, SLJIT_R0, 0, SLJIT_IMM, narrow ? 5 : 2);
    sljit_emit_op2(c, SLJIT_ADD, SLJIT_R3, 0, SLJIT_R2, 0, SLJIT_IMM, 1);
    if(narrow) sljit_emit_op2(c, SLJIT_SHL, SLJIT_R3, 0, SLJIT_R3, 0, SLJIT_IMM, 1);
    ic_miss(out, sljit_emit_cmp(c, SLJIT_GREATER, SLJIT_R0, 0, SLJIT_R3, 0), pc);
    sljit_emit_op2(c, SLJIT_MUL, SLJIT_R5, 0, SLJIT_R7, 0, SLJIT_IMM, sizeof(DictEntry));
    sljit_emit_op2(c, SLJIT_ADD, SLJIT_R5, 0, SLJIT_R5, 0,
                   SLJIT_MEM1(SLJIT_R6), entries + offsetof(c11_vector, data));
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_MEM1(SLJIT_R5), offsetof(DictEntry, hash), SLJIT_R1, 0);
    emit_store_value(c, SLJIT_R5, offsetof(DictEntry, key), RBC_B(inst));
    emit_store_value(c, SLJIT_R5, offsetof(DictEntry, val), RBC_C(inst));
    sljit_emit_op1(c, index_mov, SLJIT_MEM1(SLJIT_R4), 0, SLJIT_R7, 0);
    sljit_emit_op2(c, SLJIT_ADD, SLJIT_R7, 0, SLJIT_R7, 0, SLJIT_IMM, 1);
    sljit_emit_op1(c, SLJIT_MOV32, SLJIT_MEM1(SLJIT_R6), entries + offsetof(c11_vector, length), SLJIT_R7, 0);
    sljit_emit_op2(c, SLJIT_ADD32, SLJIT_MEM1(SLJIT_R6), offsetof(Dict, length),
                   SLJIT_MEM1(SLJIT_R6), offsetof(Dict, length), SLJIT_IMM, 1);
    bind_local(out, updated, sljit_emit_label(c));
}

static void emit_dict_add(TinyJitEmitter* out, RegBytecode inst, int pc) {
    struct sljit_compiler* c = out->compiler;
    sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0),
                   field_offset(RBC_A(inst), offsetof(py_TValue, type)));
    ic_miss(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, tp_dict), pc);
    sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0),
                   field_offset(RBC_B(inst), offsetof(py_TValue, type)));
    ic_miss(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, tp_int), pc);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R6, 0, SLJIT_MEM1(SLJIT_S0),
                   field_offset(RBC_A(inst), offsetof(py_TValue, _obj)));
    emit_write_barrier_for(c, SLJIT_R6, SLJIT_R0, RBC_C(inst)); /* the key is an int */
    sljit_emit_op2(c, SLJIT_ADD, SLJIT_R6, 0, SLJIT_R6, 0, SLJIT_IMM, offsetof(PyObject, flex));
    emit_load_int(c, RBC_B(inst), SLJIT_R1);
    sljit_emit_op1(c, SLJIT_MOV_U32, SLJIT_R2, 0, SLJIT_MEM1(SLJIT_R6), offsetof(Dict, capacity));
    sljit_emit_op1(c, SLJIT_CTZ, SLJIT_R7, 0, SLJIT_R2, 0);
    sljit_emit_op2(c, SLJIT_SUB, SLJIT_R2, 0, SLJIT_R2, 0, SLJIT_IMM, 1);
    sljit_emit_op2(c, SLJIT_LSHR, SLJIT_R3, 0, SLJIT_R1, 0, SLJIT_IMM, 32);
    sljit_emit_op2(c, SLJIT_XOR, SLJIT_R3, 0, SLJIT_R3, 0, SLJIT_R1, 0);
    sljit_emit_op2(c, SLJIT_LSHR, SLJIT_R0, 0, SLJIT_R3, 0, SLJIT_R7, 0);
    sljit_emit_op2(c, SLJIT_XOR, SLJIT_R3, 0, SLJIT_R3, 0, SLJIT_R0, 0);
    sljit_emit_op2(c, SLJIT_AND, SLJIT_R3, 0, SLJIT_R3, 0, SLJIT_R2, 0);
    sljit_emit_op1(c, SLJIT_MOV_U8, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_R6), offsetof(Dict, index_is_short));
    struct sljit_jump* wide = sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, 0);
    emit_dict_add_width(out, inst, pc, true);
    struct sljit_jump* done = sljit_emit_jump(c, SLJIT_JUMP);
    bind_local(out, wide, sljit_emit_label(c));
    emit_dict_add_width(out, inst, pc, false);
    bind_local(out, done, sljit_emit_label(c));
}

/* Share the runtime's fmod-based rounding, including signed zero/NaN/Inf.
 * These numeric leaf calls cannot allocate or invoke Python. */
static double SLJIT_FUNC tinyjit_float_floor(double a, double b) {
    double q, r;
    cpy312__float_divmod(a, b, &q, &r);
    return q;
}

static double SLJIT_FUNC tinyjit_float_pow(double a, double b) { return dmath_pow(a, b); }

static double SLJIT_FUNC tinyjit_float_mod(double a, double b) {
    double q, r;
    cpy312__float_divmod(a, b, &q, &r);
    return r;
}

static void emit_float_divmod(TinyJitEmitter* out, RegBytecode inst, int pc) {
    struct sljit_compiler* c = out->compiler;
    const bool modulo = RBC_OP(inst) == RBC_MOD;
    if(!tinypy_number_divmod_native(modulo)) {
        remember_target(out, sljit_emit_jump(c, SLJIT_JUMP), pc, TINYJIT_TARGET_SLOW);
        return;
    }
    py_Type types[2];
    if(!profile_float_inputs(out->code, pc, RBC_OP(inst), types)) { out->failed = true; return; }
    ic_miss(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_MEM1(SLJIT_S1), RUN_FIELD(type_version),
                               SLJIT_IMM, (sljit_sw)tinypy_current_vm->type_version), pc);
    /* Exact profiled types also prevent int/int from silently producing float. */
    for(int i = 0; i < 2; i++) {
        unsigned reg = i == 0 ? RBC_B(inst) : RBC_C(inst);
        sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0),
                       field_offset(reg, offsetof(py_TValue, type)));
        ic_miss(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, types[i]), pc);
        sljit_emit_fop1(c, types[i] == tp_int ? SLJIT_CONV_F64_FROM_SW : SLJIT_MOV_F64,
                        i == 0 ? SLJIT_FR0 : SLJIT_FR1, 0, SLJIT_MEM1(SLJIT_S0),
                        field_offset(reg, offsetof(py_TValue, _f64)));
    }
    sljit_emit_fset64(c, SLJIT_FR2, 0.0);
    ic_miss(out, sljit_emit_fcmp(c, SLJIT_ORDERED_EQUAL, SLJIT_FR1, 0, SLJIT_FR2, 0), pc);
    sljit_emit_icall(c, SLJIT_CALL, SLJIT_ARGS2(F64, F64, F64), SLJIT_IMM,
                     modulo ? SLJIT_FUNC_ADDR(tinyjit_float_mod) : SLJIT_FUNC_ADDR(tinyjit_float_floor));
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_MEM1(SLJIT_S0), field_offset(RBC_A(inst), 0),
                   SLJIT_IMM, scalar_header_word(tp_float));
    sljit_emit_fop1(c, SLJIT_MOV_F64, SLJIT_MEM1(SLJIT_S0),
                    field_offset(RBC_A(inst), offsetof(py_TValue, _f64)), SLJIT_FR0, 0);
}

/* Exact builtin lists with int indices need neither a Python call nor a side
 * exit. Keep the generic method call for subclasses, slices, errors and type
 * mutations. No pointer into the list survives a call that could resize it. */
static void emit_list_subscr(TinyJitEmitter* out, RegBytecode inst, int pc) {
    struct sljit_compiler* c = out->compiler;
    const bool store = RBC_OP(inst) == RBC_STORE_SUBSCR;
    const unsigned a = RBC_A(inst), b = RBC_B(inst), index = RBC_C(inst);
    py_ItemRef method = tinypy_tpfindmagic(tinypy_typeinfo(tp_list), store ? __setitem__ : __getitem__);
    if(method == NULL || method->type != tp_nativefunc ||
       method->_cfunc != (store ? tinypy_list__setitem__ : tinypy_list__getitem__)) {
        remember_target(out, sljit_emit_jump(c, SLJIT_JUMP), pc, TINYJIT_TARGET_SLOW);
        return;
    }
    ic_miss(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_MEM1(SLJIT_S1),
                               RUN_FIELD(type_version), SLJIT_IMM,
                               (sljit_sw)tinypy_current_vm->type_version), pc);
    sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0),
                   field_offset(b, offsetof(py_TValue, type)));
    ic_miss(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, tp_list), pc);
    sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0),
                   field_offset(index, offsetof(py_TValue, type)));
    ic_miss(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, tp_int), pc);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0),
                   field_offset(b, offsetof(py_TValue, _obj)));
    if(store) emit_write_barrier_for(c, SLJIT_R0, SLJIT_R1, a);
    sljit_emit_op1(c, SLJIT_MOV_S32, SLJIT_R2, 0, SLJIT_MEM1(SLJIT_R0),
                   offsetof(PyObject, flex) + offsetof(List, length));
    emit_load_int(c, index, SLJIT_R1);
    struct sljit_jump* positive = sljit_emit_cmp(c, SLJIT_SIG_GREATER_EQUAL,
                                                 SLJIT_R1, 0, SLJIT_IMM, 0);
    sljit_emit_op2(c, SLJIT_ADD, SLJIT_R1, 0, SLJIT_R1, 0, SLJIT_R2, 0);
    struct sljit_label* bounds = sljit_emit_label(c);
    if(positive == NULL || bounds == NULL) { out->failed = true; return; }
    sljit_set_label(positive, bounds);
    ic_miss(out, sljit_emit_cmp(c, SLJIT_GREATER_EQUAL, SLJIT_R1, 0, SLJIT_R2, 0), pc);
    /* R3: the storage kind (0: values; int/float: 8-byte payloads; bool: interpreter) */
    sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R3, 0, SLJIT_MEM1(SLJIT_R0),
                   offsetof(PyObject, flex) + offsetof(List, item_type));
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_R0),
                   offsetof(PyObject, flex) + offsetof(List, data));
    struct sljit_jump* compact = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R3, 0, SLJIT_IMM, 0);
    emit_value_index(c, SLJIT_R0, SLJIT_R0, 0, SLJIT_R1, 0);
    for(size_t i = 0; i < sizeof(py_TValue); i += sizeof(uint64_t)) {
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0,
                       store ? SLJIT_MEM1(SLJIT_S0) : SLJIT_MEM1(SLJIT_R0),
                       store ? field_offset(a, i) : (sljit_sw)i);
        sljit_emit_op1(c, SLJIT_MOV,
                       store ? SLJIT_MEM1(SLJIT_R0) : SLJIT_MEM1(SLJIT_S0),
                       store ? (sljit_sw)i : field_offset(a, i), SLJIT_R1, 0);
    }
    struct sljit_jump* done = sljit_emit_jump(c, SLJIT_JUMP);
    bind_local(out, compact, sljit_emit_label(c));
    ic_miss(out, sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R3, 0, SLJIT_IMM, tp_bool), pc);
    sljit_emit_op2_shift(c, SLJIT_ADD | SLJIT_SHL_IMM, SLJIT_R0, 0, SLJIT_R0, 0, SLJIT_R1, 0, 3);
    if(store) {
        /* only a value of the storage type keeps the list compact */
        sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_S0),
                       field_offset(a, offsetof(py_TValue, type)));
        ic_miss(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R1, 0, SLJIT_R3, 0), pc);
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_S0),
                       field_offset(a, offsetof(py_TValue, _i64)));
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_MEM1(SLJIT_R0), 0, SLJIT_R1, 0);
    } else {
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_MEM1(SLJIT_S0), field_offset(a, 0), SLJIT_R3, 0);
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0), 0);
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_MEM1(SLJIT_S0),
                       field_offset(a, offsetof(py_TValue, _i64)), SLJIT_R1, 0);
    }
    bind_local(out, done, sljit_emit_label(c));
}

/* This helper cannot allocate, raise or call Python. A failed primitive probe
 * has no effects, so the caller may execute the original opcode exactly once. */
static sljit_sw SLJIT_FUNC tinyjit_dict_lookup(TinyJitRun* run, sljit_sw word) {
    const RegBytecode inst = (RegBytecode)word;
    py_TValue* R = run->frame->locals;
    DictEntry* entry;
    if(!tinypy_dict_lookup_primitive(&R[RBC_B(inst)], &R[RBC_C(inst)], &entry)) return 0;
    if(RBC_OP(inst) == RBC_LOAD_SUBSCR || RBC_OP(inst) == RBC_LOAD_SUBSCR_OP ||
       RBC_OP(inst) == RBC_LOAD_SUBSCR_BRANCH) {
        if(entry == NULL) return 0; /* Preserve __missing__ and KeyError. */
        R[RBC_A(inst)] = entry->val;
    } else {
        py_newbool(&R[RBC_A(inst)], (entry != NULL) != (RBC_OP(inst) == RBC_NOT_CONTAINS));
    }
    return 1;
}

/*
 * R0 = py_isidentical(lhs, rhs) (0/1) for two py_TValues at [lm + lw] and
 * [rm + rw] (SLJIT_MEM1 bases). Strings that are not both heap objects need
 * strcmp: those jump to `slow`. Uses R0, R1 and FR0.
 */
static bool emit_identity(struct sljit_compiler* c, sljit_s32 lm, sljit_sw lw, sljit_s32 rm, sljit_sw rw,
                          TinyJumpList* slow) {
#define TINY_F(base, at, field) base, (at) + (sljit_sw)offsetof(py_TValue, field)
    struct sljit_jump* no[4];
    struct sljit_jump* yes[6];
    struct sljit_jump* kind[8];
    int nn = 0, ny = 0;
    sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R0, 0, TINY_F(lm, lw, type));
    sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R1, 0, TINY_F(rm, rw, type));
    no[nn++] = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_R1, 0);
    yes[ny++] = sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, tp_NoneType);
    kind[0] = sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, tp_int);
    kind[1] = sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, tp_nativefunc);
    kind[2] = sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, tp_float);
    kind[3] = sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, tp_bool);
    kind[4] = sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, tp_str);
    yes[ny++] = sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, tp_NotImplementedType);
    yes[ny++] = sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, tp_ellipsis);
    /* Any other type: the same heap object. */
    sljit_emit_op1(c, SLJIT_MOV_U8, SLJIT_R0, 0, TINY_F(lm, lw, is_ptr));
    no[nn++] = sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, 0);
    sljit_emit_op1(c, SLJIT_MOV_U8, SLJIT_R0, 0, TINY_F(rm, rw, is_ptr));
    no[nn++] = sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, 0);
    struct sljit_label* words = sljit_emit_label(c);
    /* int, nativefunc and objects compare their payload word (_i64/_cfunc/_obj). */
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, TINY_F(lm, lw, _i64));
    yes[ny++] = sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R0, 0, TINY_F(rm, rw, _i64));
    struct sljit_jump* to_no0 = sljit_emit_jump(c, SLJIT_JUMP);
    struct sljit_label* strings = sljit_emit_label(c);
    sljit_emit_op1(c, SLJIT_MOV_U8, SLJIT_R0, 0, TINY_F(lm, lw, is_ptr));
    sljit_emit_op1(c, SLJIT_MOV_U8, SLJIT_R1, 0, TINY_F(rm, rw, is_ptr));
    sljit_emit_op2(c, SLJIT_AND, SLJIT_R0, 0, SLJIT_R0, 0, SLJIT_R1, 0);
    if(!jump_list_push(slow, sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, 0))) return false;
    struct sljit_jump* to_words = sljit_emit_jump(c, SLJIT_JUMP);
    struct sljit_label* floats = sljit_emit_label(c);
    sljit_emit_fop1(c, SLJIT_MOV_F64, SLJIT_FR0, 0, TINY_F(lm, lw, _f64));
    yes[ny++] = sljit_emit_fcmp(c, SLJIT_ORDERED_EQUAL, SLJIT_FR0, 0, TINY_F(rm, rw, _f64));
    struct sljit_jump* to_no1 = sljit_emit_jump(c, SLJIT_JUMP);
    struct sljit_label* bools = sljit_emit_label(c);
    sljit_emit_op1(c, SLJIT_MOV_U8, SLJIT_R0, 0, TINY_F(lm, lw, _bool));
    sljit_emit_op1(c, SLJIT_MOV_U8, SLJIT_R1, 0, TINY_F(rm, rw, _bool));
    yes[ny++] = sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_R1, 0);
    struct sljit_label* false_label = sljit_emit_label(c);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_IMM, 0);
    struct sljit_jump* done = sljit_emit_jump(c, SLJIT_JUMP);
    struct sljit_label* true_label = sljit_emit_label(c);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_IMM, 1);
    struct sljit_label* end = sljit_emit_label(c);
#undef TINY_F
    if(words == NULL || strings == NULL || floats == NULL || bools == NULL || false_label == NULL ||
       true_label == NULL || end == NULL || to_no0 == NULL || to_no1 == NULL || to_words == NULL || done == NULL)
        return false;
    for(int i = 0; i < nn; i++) {
        if(no[i] == NULL) return false;
        sljit_set_label(no[i], false_label);
    }
    for(int i = 0; i < ny; i++) {
        if(yes[i] == NULL) return false;
        sljit_set_label(yes[i], true_label);
    }
    for(int i = 0; i < 5; i++)
        if(kind[i] == NULL) return false;
    sljit_set_label(kind[0], words);
    sljit_set_label(kind[1], words);
    sljit_set_label(kind[2], floats);
    sljit_set_label(kind[3], bools);
    sljit_set_label(kind[4], strings);
    sljit_set_label(to_no0, false_label);
    sljit_set_label(to_no1, false_label);
    sljit_set_label(to_words, words);
    sljit_set_label(done, end);
    return true;
}

/* IS/IS_NOT A, B, C natively; inline strings take the helper. */
static void emit_is(TinyJitEmitter* out, RegBytecode inst, int pc) {
    struct sljit_compiler* c = out->compiler;
    TinyJumpList slow = {.arena = out->arena};
    bool ok = emit_identity(c, SLJIT_MEM1(SLJIT_S0), field_offset(RBC_B(inst), 0), SLJIT_MEM1(SLJIT_S0),
                            field_offset(RBC_C(inst), 0), &slow);
    if(RBC_OP(inst) == RBC_IS_NOT) sljit_emit_op2(c, SLJIT_XOR, SLJIT_R0, 0, SLJIT_R0, 0, SLJIT_IMM, 1);
    emit_store_bool(c, RBC_A(inst), SLJIT_R0, 0);
    struct sljit_jump* done = sljit_emit_jump(c, SLJIT_JUMP);
    ok = ok && done != NULL && jump_list_bind(&slow, sljit_emit_label(c));
    emit_helper_call(out, pc);
    struct sljit_label* after = sljit_emit_label(c);
    jump_list_free(&slow);
    if(!ok || after == NULL) {
        out->failed = true;
        return;
    }
    sljit_set_label(done, after);
}

/* A rejected primitive probe has no effects. Resizing uses raw buffers and
 * cannot collect or execute Python, so the frame/caches need no refresh here. */
static sljit_sw SLJIT_FUNC tinyjit_dict_mutate(TinyJitRun* run, sljit_sw word) {
    const RegBytecode inst = (RegBytecode)word;
    py_TValue* R = run->frame->locals;
    if(RBC_OP(inst) == RBC_STORE_SUBSCR)
        return tinypy_dict_setitem_primitive(&R[RBC_B(inst)], &R[RBC_C(inst)], &R[RBC_A(inst)]);
    return tinypy_dict_delitem_primitive(&R[RBC_A(inst)], &R[RBC_B(inst)]);
}

static void emit_dict_mutate(TinyJitEmitter* out, RegBytecode inst, int pc) {
    struct sljit_compiler* c = out->compiler;
    const bool store = RBC_OP(inst) == RBC_STORE_SUBSCR;
    const unsigned object = store ? RBC_B(inst) : RBC_A(inst);
    py_ItemRef method = tinypy_tpfindmagic(tinypy_typeinfo(tp_dict), store ? __setitem__ : __delitem__);
    if(method == NULL || method->type != tp_nativefunc ||
       method->_cfunc != (store ? tinypy_dict__setitem__ : tinypy_dict__delitem__)) {
        emit_helper_call(out, pc);
        return;
    }
    struct sljit_jump* fail[3];
    sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0),
                   field_offset(object, offsetof(py_TValue, type)));
    fail[0] = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, tp_dict);
    fail[1] = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_MEM1(SLJIT_S1), RUN_FIELD(type_version),
                             SLJIT_IMM, (sljit_sw)tinypy_current_vm->type_version);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_S1, 0);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_IMM, inst);
    sljit_emit_icall(c, SLJIT_CALL, SLJIT_ARGS2(W, P, W), SLJIT_IMM, SLJIT_FUNC_ADDR(tinyjit_dict_mutate));
    fail[2] = sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, 0);
    struct sljit_jump* done = sljit_emit_jump(c, SLJIT_JUMP);
    struct sljit_label* slow = sljit_emit_label(c);
    if(done == NULL || slow == NULL) { out->failed = true; return; }
    for(int i = 0; i < 3; i++) {
        if(fail[i] == NULL) { out->failed = true; return; }
        sljit_set_label(fail[i], slow);
    }
    emit_helper_call(out, pc);
    struct sljit_label* after = sljit_emit_label(c);
    if(after == NULL) { out->failed = true; return; }
    sljit_set_label(done, after);
}

static void emit_dict_lookup(TinyJitEmitter* out, RegBytecode inst, int pc) {
    struct sljit_compiler* c = out->compiler;
    const bool load = RBC_OP(inst) == RBC_LOAD_SUBSCR || RBC_OP(inst) == RBC_LOAD_SUBSCR_OP ||
                      RBC_OP(inst) == RBC_LOAD_SUBSCR_BRANCH;
    py_ItemRef method = tinypy_tpfindmagic(tinypy_typeinfo(tp_dict), load ? __getitem__ : __contains__);
    if(method == NULL || method->type != tp_nativefunc ||
       method->_cfunc != (load ? tinypy_dict__getitem__ : tinypy_dict__contains__)) {
        emit_helper_call(out, pc);
        return;
    }
    struct sljit_jump* fail[3];
    sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0),
                   field_offset(RBC_B(inst), offsetof(py_TValue, type)));
    fail[0] = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, tp_dict);
    fail[1] = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_MEM1(SLJIT_S1), RUN_FIELD(type_version),
                             SLJIT_IMM, (sljit_sw)tinypy_current_vm->type_version);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_S1, 0);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_IMM, (sljit_sw)inst);
    sljit_emit_icall(c, SLJIT_CALL, SLJIT_ARGS2(W, P, W), SLJIT_IMM,
                     SLJIT_FUNC_ADDR(tinyjit_dict_lookup));
    fail[2] = sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, 0);
    struct sljit_jump* done = sljit_emit_jump(c, SLJIT_JUMP);
    struct sljit_label* slow = sljit_emit_label(c);
    if(done == NULL || slow == NULL) { out->failed = true; return; }
    for(int i = 0; i < 3; i++) {
        if(fail[i] == NULL) { out->failed = true; return; }
        sljit_set_label(fail[i], slow);
    }
    emit_helper_call(out, pc);
    struct sljit_label* after = sljit_emit_label(c);
    if(after == NULL) { out->failed = true; return; }
    sljit_set_label(done, after);
}

/* Kept on LOAD_SUBSCR's list-miss path so ordinary list indexing pays no
 * additional tuple checks. Tuple elements are rooted in the original frame. */
static void emit_tuple_load(TinyJitEmitter* out, RegBytecode inst, int pc) {
    struct sljit_compiler* c = out->compiler;
    py_ItemRef method = tinypy_tpfindmagic(tinypy_typeinfo(tp_tuple), __getitem__);
    if(method == NULL || method->type != tp_nativefunc || method->_cfunc != tinypy_tuple__getitem__) {
        emit_dict_lookup(out, inst, pc);
        return;
    }
    struct sljit_jump* fail[4];
    sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0),
                   field_offset(RBC_B(inst), offsetof(py_TValue, type)));
    fail[0] = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, tp_tuple);
    fail[1] = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_MEM1(SLJIT_S1), RUN_FIELD(type_version),
                             SLJIT_IMM, (sljit_sw)tinypy_current_vm->type_version);
    sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0),
                   field_offset(RBC_C(inst), offsetof(py_TValue, type)));
    fail[2] = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, tp_int);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0),
                   field_offset(RBC_B(inst), offsetof(py_TValue, _obj)));
    sljit_emit_op1(c, SLJIT_MOV_S32, SLJIT_R2, 0, SLJIT_MEM1(SLJIT_R0), offsetof(PyObject, slots));
    emit_load_int(c, RBC_C(inst), SLJIT_R1);
    struct sljit_jump* positive = sljit_emit_cmp(c, SLJIT_SIG_GREATER_EQUAL, SLJIT_R1, 0, SLJIT_IMM, 0);
    sljit_emit_op2(c, SLJIT_ADD, SLJIT_R1, 0, SLJIT_R1, 0, SLJIT_R2, 0);
    struct sljit_label* bounds = sljit_emit_label(c);
    if(positive == NULL || bounds == NULL) { out->failed = true; return; }
    sljit_set_label(positive, bounds);
    fail[3] = sljit_emit_cmp(c, SLJIT_GREATER_EQUAL, SLJIT_R1, 0, SLJIT_R2, 0);
    emit_value_index(c, SLJIT_R2, SLJIT_R0, 0, SLJIT_R1, 0);
    emit_load_value(c, RBC_A(inst), SLJIT_R2, offsetof(PyObject, flex));
    struct sljit_jump* done = sljit_emit_jump(c, SLJIT_JUMP);
    struct sljit_label* slow = sljit_emit_label(c);
    if(done == NULL || slow == NULL) { out->failed = true; return; }
    for(int i = 0; i < 4; i++) {
        if(fail[i] == NULL) { out->failed = true; return; }
        sljit_set_label(fail[i], slow);
    }
    emit_dict_lookup(out, inst, pc);
    struct sljit_label* after = sljit_emit_label(c);
    if(after == NULL) { out->failed = true; return; }
    sljit_set_label(done, after);
}

/* ------------------------------------------------------------------------ */
/* Scalar replacement (escape.h)                                             */
/*                                                                           */
/* A virtual object lives as its slots in the GC-rooted save area            */
/* (run->vsave) while its alias mask is non-zero; the registers naming it    */
/* hold nil. Whatever leaves native code first stores the real object into   */
/* exactly the registers whose bits are set, so the interpreter always sees  */
/* the unoptimized state.                                                    */
/* ------------------------------------------------------------------------ */


/* Create virtual `index` for real into every register that names it. */
static void materialize_virtual(TinyJitRun* run, int index) {
    const JitEaVirtual* v = &run->compiled->ea.virtuals[index];
    const uint64_t mask = (uint64_t)run->masks[index];
    run->masks[index] = 0;
    if(mask == 0) return;
    py_TValue* R = run->frame->locals;
    int first = -1;
    for(int bit = 0; bit < v->alias_count && first < 0; bit++) {
        if(mask & (UINT64_C(1) << bit)) first = v->alias_regs[bit];
    }
    py_TValue* save = run->vsave + v->save_offset;
    /* The first register roots the object before anything else can allocate. */
    switch(v->kind) {
        case JIT_EA_TUPLE: {
            py_Ref items = py_newtuple(&R[first], v->slot_count);
            for(int i = 0; i < v->slot_count; i++) items[i] = save[i];
            break;
        }
        case JIT_EA_LIST: tinypy_list_from_values(&R[first], save, v->slot_count); break;
        case JIT_EA_OBJECT:
            /*
             * The fields as the program left them, written in __init__'s store
             * order: re-running __init__ (or setattr) would observe class
             * changes made since the allocation.
             */
            py_newobject(&R[first], v->type, TINYPY_OBJ_SHAPED_SLOTS, 0);
            for(int i = 0; i < v->field_count; i++) py_setdict(&R[first], v->fields[i].name, &save[i]);
            break;
    }
    for(int bit = 0; bit < v->alias_count; bit++) {
        if(mask & (UINT64_C(1) << bit)) R[v->alias_regs[bit]] = R[first];
    }
    TinyJitContext* context = run->vm->regjit_userdata;
    if(context != NULL) context->materialized++;
}

static void materialize_all(TinyJitRun* run) {
    const int count = run->compiled->ea.virtual_count;
    for(int i = 0; i < count; i++) {
        if(run->masks[i] != 0) materialize_virtual(run, i);
    }
}

/* Consume a scalar-replaced operand without exposing nil to Python. Every
 * guard precedes allocation/effects; fallback materializes aliases and runs
 * the original opcode exactly once (including reflected dispatch/errors). */
static sljit_sw SLJIT_FUNC tinyjit_virtual_factory(TinyJitRun* run, sljit_sw pc) {
    VM* vm = run->vm;
    const RegBytecode inst = c11__getitem(RegBytecode, &run->code->code, pc);
    const JitEaSite* site = &run->compiled->ea.sites[pc];
    py_TValue* R = run->frame->locals;
    run->frame->ip = c11__getitem(int32_t, &run->code->source_ip, pc);
    if(vm->trace_info.func != NULL ||
       (vm->heap.gc_enabled && vm->heap.gc_counter >= vm->heap.gc_threshold)
#if TINYPY_ENABLE_WATCHDOG
       || vm->watchdog_info.max_reset_time > 0
#endif
       ) goto fallback;
    for(unsigned k = 0; k < site->count; k++) {
        const unsigned index = site->virtual_index[k];
        const JitEaVirtual* v = &run->compiled->ea.virtuals[index];
        const uint64_t aliases = (uint64_t)run->masks[index];
        int left = v->reg_bit[RBC_B(inst)], right = v->reg_bit[RBC_C(inst)];
        unsigned mask = (left >= 0 && (aliases & (UINT64_C(1) << left)) ? 1u : 0u) |
                        (right >= 0 && (aliases & (UINT64_C(1) << right)) ? 2u : 0u);
        if(!mask) continue;
        if(run->compiled->validated[index] != vm->type_version) goto fallback;
        Function* fn = factory_operator((mask & 1) ? v->type : R[RBC_B(inst)].type, RBC_OP(inst));
        if(fn == NULL) goto fallback;
        const TinyFactoryPlan* plan = ((TinyJitCode*)fn->decl->regcode->jit_code)->factory;
        py_TValue args[2] = {R[RBC_B(inst)], R[RBC_C(inst)]};
        if(!try_factory(vm, fn, plan, args, v, run->vsave + v->save_offset, mask)) goto fallback;
        R[RBC_A(inst)] = vm->last_retval;
        ((TinyJitContext*)vm->regjit_userdata)->virtual_factory_returns++;
        return 1;
    }
fallback:
    materialize_all(run);
    return tinyjit_helper_step(run, pc, RegVM__jit_step_fn(RBC_OP(inst)));
}

/* Leaving native code, or about to run the real operation on an object. */
static sljit_sw SLJIT_FUNC tinyjit_materialize(TinyJitRun* run) {
    materialize_all(run);
    return 1;
}

/* The VM's type_version moved: are the assumptions about this class still true? */
static sljit_sw SLJIT_FUNC tinyjit_revalidate(TinyJitRun* run, sljit_sw index) {
    TinyJitCode* compiled = (TinyJitCode*)run->compiled;
    if(!JitEa__object_valid(&compiled->ea.virtuals[index])) return 0;
    compiled->validated[index] = run->vm->type_version;
    return 1;
}

static void emit_materialize_call(struct sljit_compiler* c) {
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_S1, 0);
    sljit_emit_icall(c, SLJIT_CALL, SLJIT_ARGS1(W, P), SLJIT_IMM, SLJIT_FUNC_ADDR(tinyjit_materialize));
}

static sljit_sw SLJIT_FUNC tinyjit_materialize_mask(TinyJitRun* run, sljit_sw mask) {
    for(int i = 0; i < run->compiled->ea.virtual_count; i++) {
        if((mask & ((sljit_sw)1 << i)) && run->masks[i]) materialize_virtual(run, i);
    }
    return 1;
}

/* Partial escape: materialize only the selected objects, and avoid the helper
 * altogether on paths where their aliases already name real objects. */
static void emit_partial_escape(TinyJitEmitter* out, uint16_t mask) {
    struct sljit_compiler* c = out->compiler;
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_IMM, 0);
    for(int i = 0; i < out->ea->virtual_count; i++) {
        if(mask & (1u << i))
            sljit_emit_op2(c, SLJIT_OR, SLJIT_R0, 0, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S1), RUN_MASK(i));
    }
    struct sljit_jump* real = sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, 0);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_S1, 0);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_IMM, mask);
    sljit_emit_icall(c, SLJIT_CALL, SLJIT_ARGS2(W, P, W), SLJIT_IMM,
                     SLJIT_FUNC_ADDR(tinyjit_materialize_mask));
    struct sljit_label* done = sljit_emit_label(c);
    if(real == NULL || done == NULL) out->failed = true;
    else sljit_set_label(real, done);
}

/* Copy one value between [R1 + slot] (the save area) and a RegVM register, via R0. */
static void emit_slot_copy(struct sljit_compiler* c, bool to_slot, unsigned reg, unsigned slot) {
    for(size_t w = 0; w < sizeof(py_TValue); w += sizeof(uint64_t)) {
        const sljit_sw at_reg = field_offset(reg, w);
        const sljit_sw at_slot = (sljit_sw)(slot * sizeof(py_TValue) + w);
        if(to_slot) {
            sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0), at_reg);
            sljit_emit_op1(c, SLJIT_MOV, SLJIT_MEM1(SLJIT_R1), at_slot, SLJIT_R0, 0);
        } else {
            sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_R1), at_slot);
            sljit_emit_op1(c, SLJIT_MOV, SLJIT_MEM1(SLJIT_S0), at_reg, SLJIT_R0, 0);
        }
    }
}

static void emit_slot_template(struct sljit_compiler* c, unsigned slot, const py_TValue* value) {
    for(size_t w = 0; w < sizeof(py_TValue); w += sizeof(uint64_t)) {
        uint64_t word;
        memcpy(&word, (const unsigned char*)value + w, sizeof(word));
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_MEM1(SLJIT_R1), (sljit_sw)(slot * sizeof(py_TValue) + w),
                       SLJIT_IMM, (sljit_sw)word);
    }
}

/*
 * Jump to `fail` unless run->type_version is the version virtual `index` was
 * validated at; with `revalidate`, a mismatch first re-checks the class.
 */
static struct sljit_jump* emit_validated_check(TinyJitEmitter* out, int index, bool revalidate) {
    struct sljit_compiler* c = out->compiler;
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_S1), RUN_FIELD(type_version));
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R2, 0, SLJIT_IMM,
                   (sljit_sw)(uintptr_t)&out->target->validated[index]);
    if(!revalidate) return sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R2), 0);
    struct sljit_jump* valid = sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R2), 0);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_S1, 0);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_IMM, (sljit_sw)index);
    sljit_emit_icall(c, SLJIT_CALL, SLJIT_ARGS2(W, P, W), SLJIT_IMM,
                     SLJIT_FUNC_ADDR(tinyjit_revalidate));
    struct sljit_jump* fail = sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, 0);
    struct sljit_label* ok = sljit_emit_label(c);
    if(valid == NULL || ok == NULL) {
        out->failed = true;
        return fail;
    }
    sljit_set_label(valid, ok);
    return fail;
}

/*
 * The allocation. Objects are guarded first (exactly this class, the class
 * state the analysis assumed); a failed guard leaves before anything changed,
 * so the interpreter performs the real call. Registers that still named the
 * previous object lose it here (the analysis proved them dead).
 */
static void emit_virtual_build(TinyJitEmitter* out, int index, int pc) {
    struct sljit_compiler* c = out->compiler;
    const JitEaVirtual* v = &out->ea->virtuals[index];
    const unsigned a = v->result_reg;
    if(v->kind == JIT_EA_OBJECT) {
        /* An elided CALL retains its safepoint and call limits. Exit before
         * touching saved fields so callbacks see the pre-call Python state. */
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S1), RUN_FIELD(vm));
        remember(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_MEM1(SLJIT_R0),
                                    offsetof(VM, trace_info.func), SLJIT_IMM, 0), pc, true);
        sljit_emit_op1(c, SLJIT_MOV_U8, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0), offsetof(VM, heap.gc_enabled));
        struct sljit_jump* gc_disabled = sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R1, 0, SLJIT_IMM, 0);
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0), offsetof(VM, heap.gc_counter));
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R2, 0, SLJIT_MEM1(SLJIT_R0), offsetof(VM, heap.gc_threshold));
        remember(out, sljit_emit_cmp(c, SLJIT_GREATER_EQUAL, SLJIT_R1, 0, SLJIT_R2, 0), pc, true);
        struct sljit_label* gc_ok = sljit_emit_label(c);
        if(gc_disabled == NULL || gc_ok == NULL) { out->failed = true; return; }
        sljit_set_label(gc_disabled, gc_ok);
        sljit_emit_op1(c, SLJIT_MOV_S32, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0), offsetof(VM, recursion_depth));
        sljit_emit_op2(c, SLJIT_ADD, SLJIT_R1, 0, SLJIT_R1, 0, SLJIT_IMM, 1);
        sljit_emit_op1(c, SLJIT_MOV_S32, SLJIT_R2, 0, SLJIT_MEM1(SLJIT_R0), offsetof(VM, max_recursion_depth));
        remember(out, sljit_emit_cmp(c, SLJIT_SIG_GREATER_EQUAL, SLJIT_R1, 0, SLJIT_R2, 0), pc, true);
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0), offsetof(VM, stack.sp));
        sljit_emit_op2(c, SLJIT_ADD, SLJIT_R1, 0, SLJIT_R1, 0, SLJIT_IMM,
                       (v->init_decl->regcode->nregs + 2) * sizeof(py_TValue));
        remember(out, sljit_emit_cmp(c, SLJIT_GREATER, SLJIT_R1, 0,
                                     SLJIT_MEM1(SLJIT_R0), offsetof(VM, stack.end)), pc, true);
#if TINYPY_ENABLE_WATCHDOG
        remember(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_MEM1(SLJIT_R0),
                                    offsetof(VM, watchdog_info.max_reset_time), SLJIT_IMM, 0), pc, true);
#endif
        const py_TypeInfo* ti = tinypy_typeinfo(v->type);
        sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_S0),
                       field_offset(a, offsetof(py_TValue, type)));
        remember(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R1, 0, SLJIT_IMM, tp_type), pc, true);
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_S0),
                       field_offset(a, offsetof(py_TValue, _obj)));
        remember(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R1, 0, SLJIT_IMM,
                                     (sljit_sw)(uintptr_t)ti->self._obj), pc, true);
        sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_S0),
                       field_offset(a + 1, offsetof(py_TValue, type)));
        remember(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R1, 0, SLJIT_IMM, tp_nil), pc, true);
        remember(out, emit_validated_check(out, index, true), pc, true);
    }
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_S1), RUN_FIELD(vsave));
    if(v->kind == JIT_EA_OBJECT) {
        for(int f = 0; f < v->field_count; f++) {
            const JitEaField* field = &v->fields[f];
            if(field->component >= 0) {
                emit_slot_copy(c, true, v->component_base + (unsigned)field->component,
                               v->save_offset + (unsigned)f);
            } else {
                emit_slot_template(c, v->save_offset + (unsigned)f, &field->constant);
            }
        }
    } else {
        for(unsigned i = 0; i < v->slot_count; i++) {
            emit_slot_copy(c, true, v->component_base + i, v->save_offset + i);
        }
    }
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_MEM1(SLJIT_S1), RUN_MASK(index), SLJIT_IMM,
                   (sljit_sw)(UINT64_C(1) << v->reg_bit[a]));
    emit_template(c, a, py_NIL());
}

/*
 * A use reaches an object through register site->reg; several virtual objects
 * may arrive there, so each one's alias bit is tested in turn. If none is set,
 * the register holds a real object (another path, or a frame introspection
 * forced it) and the interpreter's own helper runs the instruction. A class
 * change since validation (objects) or a `len` that is not the builtin first
 * materializes, then does the same.
 */
static void emit_virtual_use(TinyJitEmitter* out, const JitEaSite* site, RegBytecode inst, int pc) {
    if(site->action == JIT_EA_FACTORY) {
        struct sljit_compiler* c = out->compiler;
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_S1, 0);
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_IMM, (sljit_sw)pc);
        sljit_emit_icall(c, SLJIT_CALL, SLJIT_ARGS2(W, P, W), SLJIT_IMM,
                         SLJIT_FUNC_ADDR(tinyjit_virtual_factory));
        remember_target(out, sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, 0),
                        pc, TINYJIT_TARGET_ERROR);
        return;
    }
    struct sljit_compiler* c = out->compiler;
    const unsigned a = RBC_A(inst);
    struct sljit_jump* to_materialize[2 * JIT_EA_MAX_SITE_VIRTUALS + 2];
    struct sljit_jump* to_done[JIT_EA_MAX_SITE_VIRTUALS];
    int nmaterialize = 0, ndone = 0;
    bool failed = false;

    if(site->action == JIT_EA_LEN) {
        /* len must still be the builtin, called with no bound self. */
        sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_S0),
                       field_offset(a, offsetof(py_TValue, type)));
        to_materialize[nmaterialize++] = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R1, 0, SLJIT_IMM, tp_nativefunc);
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_S0),
                       field_offset(a, offsetof(py_TValue, _cfunc)));
        to_materialize[nmaterialize++] = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R1, 0, SLJIT_IMM,
                                                        (sljit_sw)(uintptr_t)out->ea->len_cfunc);
        sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_S0),
                       field_offset(a + 1, offsetof(py_TValue, type)));
        to_materialize[nmaterialize++] = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R1, 0, SLJIT_IMM, tp_nil);
    }
    for(int k = 0; k < site->count; k++) {
        const int index = site->virtual_index[k];
        const JitEaVirtual* v = &out->ea->virtuals[index];
        const unsigned slot = v->save_offset + site->arg[k];
        const unsigned through = site->fused ? site->fused_src : site->reg;
        sljit_emit_op2u(c, SLJIT_AND | SLJIT_SET_Z, SLJIT_MEM1(SLJIT_S1), RUN_MASK(index),
                        SLJIT_IMM, (sljit_sw)(UINT64_C(1) << v->reg_bit[through]));
        struct sljit_jump* next = sljit_emit_jump(c, SLJIT_ZERO);
        if(v->kind == JIT_EA_OBJECT) to_materialize[nmaterialize++] = emit_validated_check(out, index, false);
        if(site->action == JIT_EA_SETSUBSCR || site->action == JIT_EA_SUBSCR ||
           site->action == JIT_EA_LEN) {
            /* The analysis checked the canonical sequence method. A later
             * mutation restores the object before calling the live method. */
            to_materialize[nmaterialize++] = sljit_emit_cmp(c, SLJIT_NOT_EQUAL,
                SLJIT_MEM1(SLJIT_S1), RUN_FIELD(type_version), SLJIT_IMM,
                (sljit_sw)tinypy_current_vm->type_version);
        }
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_S1), RUN_FIELD(vsave));
        switch(site->action) {
            case JIT_EA_UNPACK:
                for(unsigned i = 0; i < v->slot_count; i++) emit_slot_copy(c, false, a + i, v->save_offset + i);
                break;
            case JIT_EA_SUBSCR:
            case JIT_EA_ATTR:
                emit_slot_copy(c, false, a, slot);
                break;
            case JIT_EA_SETATTR:
            case JIT_EA_SETSUBSCR:
                emit_slot_copy(c, true, a, slot); /* R[A] is the value */
                break;
            case JIT_EA_LEN: {
                py_TValue count = {0};
                py_newint(&count, v->slot_count);
                emit_template(c, a, &count);
                break;
            }
            default: failed = true; break;
        }
        to_done[ndone++] = sljit_emit_jump(c, SLJIT_JUMP);
        struct sljit_label* after_test = sljit_emit_label(c);
        if(next == NULL || after_test == NULL) failed = true;
        else sljit_set_label(next, after_test);
    }
    /* No bit set: a real object. */
    struct sljit_jump* real = sljit_emit_jump(c, SLJIT_JUMP);
    struct sljit_label* materialize = sljit_emit_label(c);
    emit_materialize_call(c);
    /* A fused MOVE copied nil into the use's register: give it the object too. */
    if(site->fused) emit_copy_value(c, site->reg, site->fused_src);
    struct sljit_label* slow = sljit_emit_label(c);
    emit_helper_call(out, pc);
    struct sljit_label* done = sljit_emit_label(c);
    if(failed || real == NULL || materialize == NULL || slow == NULL || done == NULL) {
        out->failed = true;
        return;
    }
    sljit_set_label(real, slow);
    for(int i = 0; i < nmaterialize; i++) {
        if(to_materialize[i] == NULL) { out->failed = true; return; }
        sljit_set_label(to_materialize[i], materialize);
    }
    for(int i = 0; i < ndone; i++) {
        if(to_done[i] == NULL) { out->failed = true; return; }
        sljit_set_label(to_done[i], done);
    }
}
/* Alias bits the instruction at `pc` overwrites, for every virtual object. */
static void emit_alias_clears(TinyJitEmitter* out, int first_pc, int last_pc) {
    struct sljit_compiler* c = out->compiler;
    for(int i = 0; i < out->ea->virtual_count; i++) {
        uint64_t mask = 0;
        for(int pc = first_pc; pc < last_pc; pc++) mask |= out->ea->virtuals[i].clear[pc];
        if(mask == 0) continue;
        sljit_emit_op2(c, SLJIT_AND, SLJIT_MEM1(SLJIT_S1), RUN_MASK(i),
                       SLJIT_MEM1(SLJIT_S1), RUN_MASK(i), SLJIT_IMM, (sljit_sw)~mask);
    }
}

/*
 * MOVE dst <- src at `pc`: dst names whatever src names (alias bit copied).
 * Only bits the dataflow says may be set there cost anything. src >= 256
 * means "names nothing" (a fused MOVE).
 */
static void emit_alias_move(TinyJitEmitter* out, int pc, unsigned dst, unsigned src) {
    struct sljit_compiler* c = out->compiler;
    for(int i = 0; i < out->ea->virtual_count; i++) {
        const JitEaVirtual* v = &out->ea->virtuals[i];
        const int d = v->reg_bit[dst];
        if(d < 0) continue;
        const uint64_t maybe = v->maybe[pc];
        const bool d_maybe = (maybe >> d) & 1u;
        const int s = src < 256 ? v->reg_bit[src] : -1;
        const bool s_maybe = s >= 0 && ((maybe >> s) & 1u);
        if(!s_maybe) {
            if(d_maybe) {
                sljit_emit_op2(c, SLJIT_AND, SLJIT_MEM1(SLJIT_S1), RUN_MASK(i),
                               SLJIT_MEM1(SLJIT_S1), RUN_MASK(i), SLJIT_IMM,
                               (sljit_sw)~(UINT64_C(1) << d));
            }
            continue;
        }
        if(d == s) continue;
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_S1), RUN_MASK(i));
        sljit_emit_op2(c, SLJIT_LSHR, SLJIT_R2, 0, SLJIT_R1, 0, SLJIT_IMM, s);
        sljit_emit_op2(c, SLJIT_AND, SLJIT_R2, 0, SLJIT_R2, 0, SLJIT_IMM, 1);
        sljit_emit_op2(c, SLJIT_SHL, SLJIT_R2, 0, SLJIT_R2, 0, SLJIT_IMM, d);
        if(d_maybe) {
            sljit_emit_op2(c, SLJIT_AND, SLJIT_R1, 0, SLJIT_R1, 0, SLJIT_IMM,
                           (sljit_sw)~(UINT64_C(1) << d));
        }
        sljit_emit_op2(c, SLJIT_OR, SLJIT_MEM1(SLJIT_S1), RUN_MASK(i), SLJIT_R1, 0, SLJIT_R2, 0);
    }
}
/* Fuse a global read, immediate integer operation and write to the same name.
 * One checked namespace slot serves both accesses. Failures take this LOAD's
 * ordinary helper and then the original arithmetic/store, with no committed
 * frame or namespace writes. Labels for those instructions remain available. */
static bool emit_global_update(TinyJitEmitter* out, const CodeObject* source,
                               RegBytecode load, int pc) {
    const RegCode* code = out->code;
    int arithmetic_pc = pc + 1;
    while(arithmetic_pc < code->code.length &&
          RBC_OP(c11__getitem(RegBytecode, &code->code, arithmetic_pc)) == RBC_NOP) {
        if(out->entry[arithmetic_pc]) return false;
        arithmetic_pc++;
    }
    const int store_pc = arithmetic_pc + 1;
    if(store_pc + 1 >= code->code.length || out->entry[arithmetic_pc] || out->entry[store_pc] ||
       (out->ea->materialize != NULL && out->ea->materialize[store_pc]))
        return false;
    const RegBytecode arith = c11__getitem(RegBytecode, &code->code, arithmetic_pc);
    const RegBytecode store = c11__getitem(RegBytecode, &code->code, store_pc);
    sljit_s32 operation;
    switch(RBC_OP(arith)) {
        case RBC_ADD_I8: operation = SLJIT_ADD; break;
        case RBC_SUB_I8: operation = SLJIT_SUB; break;
        case RBC_MUL_I8: operation = SLJIT_MUL; break;
        default: return false;
    }
    if(RBC_OP(store) != RBC_STORE_GLOBAL || RBC_BX(store) != RBC_BX(load) ||
       RBC_B(arith) != RBC_A(load) || RBC_A(store) != RBC_A(arith)) return false;
    struct sljit_compiler* c = out->compiler;
    const py_Name name = c11__getitem(py_Name, &source->names, RBC_BX(load));
    emit_cache_entry(out, pc, REG_IC_KIND_GLOBAL);
    emit_require_variant(out, pc, REG_GLOBAL_CACHE_GLOBAL);
    emit_dict_guard(out, pc, RUN_FIELD(globals), IC_FIELD(guard0), IC_FIELD(version0));
    emit_dict_item_address(out, pc, IC_FIELD(index0), name);
    const sljit_sw value = offsetof(NameDict_KV, value);
    sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_R2),
                   value + offsetof(py_TValue, type));
    ic_miss(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, tp_int), pc);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R2),
                   value + offsetof(py_TValue, _i64));
    sljit_emit_op2(c, operation | SLJIT_SET_OVERFLOW, SLJIT_R1, 0,
                   SLJIT_R1, 0, SLJIT_IMM, RBC_I8(arith));
    ic_miss(out, sljit_emit_jump(c, SLJIT_OVERFLOW), pc);
    emit_alias_clears(out, pc + 1, store_pc + 1);
    emit_load_value(c, RBC_A(load), SLJIT_R2, value);
    emit_store_int(c, RBC_A(arith), SLJIT_R1, 0);
    emit_store_value(c, SLJIT_R2, value, RBC_A(arith));
    emit_branch(out, pc, store_pc + 1);
    return true;
}

/* IC fast path already emitted: skip over the slow path that follows it. */
static void emit_slow_path(TinyJitEmitter* out, int pc) {
    struct sljit_compiler* c = out->compiler;
    struct sljit_jump* done = sljit_emit_jump(c, SLJIT_JUMP);
    out->slow[pc] = sljit_emit_label(c);
    const RegBytecode inst = c11__getitem(RegBytecode, &out->code->code, pc);
    if(RBC_OP(inst) == RBC_LOAD_SUBSCR || RBC_OP(inst) == RBC_LOAD_SUBSCR_OP ||
       RBC_OP(inst) == RBC_LOAD_SUBSCR_BRANCH) emit_tuple_load(out, inst, pc);
    else if(RBC_OP(inst) == RBC_STORE_SUBSCR) emit_dict_mutate(out, inst, pc);
    else emit_helper_call(out, pc);
    struct sljit_label* after = sljit_emit_label(c);
    if(done == NULL || out->slow[pc] == NULL || after == NULL) {
        out->failed = true;
        return;
    }
    sljit_set_label(done, after);
}

static bool emit_lir_effect(TinyJitEmitter* out, int pc) {
    const RegBytecode word = c11__getitem(RegBytecode, &out->code->code, pc);
    const RegOpcode op = RBC_OP(word);
    if(out->kind[pc] == TINYJIT_SITE_HELPER) {
        if((op == RBC_CALL || op == RBC_CALL_IC) && emit_trivial_call(out, word, pc))
            return !out->failed;
        if(op == RBC_DELETE_SUBSCR) {
            emit_dict_mutate(out, word, pc);
            return !out->failed;
        }
        if(op == RBC_POW) {
            emit_pow_float(out, word, pc);
            return !out->failed;
        }
        if(op == RBC_FOR_DICT_UNPACK || op == RBC_FOR_UNPACK) {
            const int offset = iter_unpack_offset(out, pc);
            if(offset) {
                const RegBytecode unpack = c11__getitem(RegBytecode, &out->code->code, pc + offset);
                if(offset == 1 && op == RBC_FOR_DICT_UNPACK && RBC_C(unpack) == 2)
                    emit_dict_iter_step(out, word, pc, true);
                else if(offset == 1 && op == RBC_FOR_UNPACK && RBC_B(unpack) == RBC_A(word) + 1u &&
                        RBC_C(unpack) > 0 && RBC_C(unpack) <= 8 && RegProfile__site(out->code, pc) != NULL)
                    emit_iter_unpack_native(out, word, pc, unpack); /* unprofiled: the helper profiles */
                else
                    emit_iter_unpack_helper(out, word, pc);
                emit_branch(out, pc, pc + offset + 1);
                if(offset > 1) jit_trace(NULL, "MIR pc=%d fused nonadjacent iterator/unpack", pc);
            } else {
                emit_iter_helper(out, word, pc);
            }
            return !out->failed;
        }
        emit_helper_call(out, pc);
        return !out->failed;
    }
    if(out->kind[pc] != TINYJIT_SITE_NATIVE) return false;
    const CodeObject* source = ((const TinyJitCode*)out->target)->source;
    switch(op) {
        case RBC_LOAD_GLOBAL: case RBC_LOAD_GLOBAL_IC: case RBC_LOAD_GLOBAL_CALL_IC:
            if(emit_global_update(out, source, word, pc))
                jit_trace(NULL, "MIR pc=%d fused global update", pc);
            else
                emit_load_global(out, source, word, pc);
            break;
        case RBC_LOAD_NONLOCAL: case RBC_LOAD_NONLOCAL_IC: case RBC_LOAD_NONLOCAL_CALL_IC:
            ic_miss(out, sljit_emit_cmp(out->compiler, SLJIT_NOT_EQUAL, SLJIT_MEM1(SLJIT_S1),
                                        RUN_FIELD(has_closure), SLJIT_IMM, 0), pc);
            if(emit_global_update(out, source, word, pc))
                jit_trace(NULL, "MIR pc=%d fused global update", pc);
            else
                emit_load_global(out, source, word, pc);
            break;
        case RBC_STORE_GLOBAL: emit_store_global(out, source, word, pc); break;
        case RBC_LOAD_SUBSCR: case RBC_LOAD_SUBSCR_OP: case RBC_LOAD_SUBSCR_BRANCH: case RBC_STORE_SUBSCR:
            emit_list_subscr(out, word, pc); break;
        case RBC_LIST_APPEND: emit_list_append(out, word, pc); break;
        case RBC_DICT_ADD: emit_dict_add(out, word, pc); break;
        case RBC_LOAD_ATTR: case RBC_LOAD_ATTR_IC: case RBC_LOAD_ATTR_OP_IC: case RBC_LOAD_ATTR_BRANCH_IC:
            emit_load_attr(out, word, pc); break;
        case RBC_STORE_ATTR: case RBC_STORE_ATTR_IC: emit_store_attr(out, word, pc); break;
        case RBC_LOAD_METHOD: case RBC_LOAD_METHOD_IC: case RBC_LOAD_METHOD_CALL_IC:
            emit_load_method(out, word, pc); break;
        default: return false;
    }
    emit_slow_path(out, pc);
    return !out->failed;
}

static bool emit_instructions(TinyJitEmitter* out,
                              const RegCode* code, const CodeObject* source,
                              const TinyJitIsland* islands, int island_count) {
    struct sljit_compiler* c = out->compiler;
    int island_index = 0;
    bool falls_into = false; /* the previous PC was emitted here and may fall through */
    for(int pc = 0; pc < code->code.length; pc++) {
        if(island_index < island_count && islands[island_index].first_pc == pc) {
            const TinyJitIsland* island = &islands[island_index];
            if(!emit_lir_island(out, island)) return false;
            island_index++;
            falls_into = island->hole_island;
            continue;
        }
        if(out->covered != NULL && out->covered[pc]) {
            /* A region hole falling back into the region: its side entry. */
            if(falls_into) remember(out, sljit_emit_jump(c, SLJIT_JUMP), pc, false);
            falls_into = false;
            continue;
        }
        falls_into = true;
        const RegBytecode inst = c11__getitem(RegBytecode, &code->code, pc);
        const RegOpcode op = RBC_OP(inst);
        const unsigned a = RBC_A(inst);
        const unsigned b = RBC_B(inst);
        out->blocks[pc] = sljit_emit_label(c);
        if(out->blocks[pc] == NULL) return false;

        if(out->ea->materialize != NULL && out->ea->materialize[pc])
            emit_partial_escape(out, out->ea->materialize[pc]);

        if(out->kind[pc] == TINYJIT_SITE_VIRTUAL) {
            const JitEaSite* site = &out->ea->sites[pc];
            if(site->action == JIT_EA_BUILD) {
                emit_alias_clears(out, pc, pc + 1); /* other objects named by the result */
                emit_virtual_build(out, site->virtual_index[0], pc);
            } else {
                emit_virtual_use(out, site, inst, pc);
                emit_alias_clears(out, pc, pc + 1); /* the use's own results */
            }
            if(out->failed || sljit_get_compiler_error(c) != SLJIT_SUCCESS) return false;
            continue;
        }
        if(op != RBC_MOVE) emit_alias_clears(out, pc, pc + 1);

        if(out->kind[pc] == TINYJIT_SITE_EXIT) {
            /* Unsupported, or the shared profile says native code would not pay off. */
            emit_side_exit(out, pc);
            if(out->failed || sljit_get_compiler_error(c) != SLJIT_SUCCESS) return false;
            continue;
        }
        /* Every island site belongs to an island; reaching one here is a bug. */
        if(out->kind[pc] == TINYJIT_SITE_ISLAND || out->kind[pc] == TINYJIT_SITE_FLOAT_ISLAND) return false;
        if(out->kind[pc] == TINYJIT_SITE_HELPER) {
            if((op == RBC_CALL || op == RBC_CALL_IC) && emit_trivial_call(out, inst, pc)) {
                if(out->failed || sljit_get_compiler_error(c) != SLJIT_SUCCESS) return false;
                continue;
            }
            const int unpack_offset = is_iter_helper_op(op) ? iter_unpack_offset(out, pc) : 0;
            if(unpack_offset) {
                const RegBytecode unpack = c11__getitem(RegBytecode, &code->code, pc + unpack_offset);
                if(unpack_offset == 1 && (op == RBC_FOR_DICT || op == RBC_FOR_DICT_UNPACK) && RBC_C(unpack) == 2)
                    emit_dict_iter_step(out, inst, pc, true);
                else
                    emit_iter_unpack_helper(out, inst, pc);
                if(unpack_offset > 1) {
                    emit_branch(out, pc, pc + unpack_offset + 1);
                    if(out->failed || sljit_get_compiler_error(c) != SLJIT_SUCCESS) return false;
                    continue;
                }
                /* The unpack at pc + 1 is done: keep its block label and alias bookkeeping. */
                out->blocks[pc + 1] = sljit_emit_label(c);
                if(out->blocks[pc + 1] == NULL) return false;
                emit_alias_clears(out, pc + 1, pc + 2);
                if(out->failed || sljit_get_compiler_error(c) != SLJIT_SUCCESS) return false;
                pc++;
                continue;
            }
            if(op == RBC_FOR_LIST || op == RBC_FOR_TUPLE) emit_sequence_iteration(out, inst, pc);
            else if(op == RBC_FOR_STR) emit_string_iteration(out, inst, pc);
            else if(op == RBC_FOR_DICT || op == RBC_FOR_DICT_UNPACK) emit_dict_iter_step(out, inst, pc, false);
            else if(is_iter_helper_op(op)) emit_iter_helper(out, inst, pc);
            else if(op == RBC_CONTAINS || op == RBC_NOT_CONTAINS) emit_dict_lookup(out, inst, pc);
            else if(op == RBC_IS || op == RBC_IS_NOT) emit_is(out, inst, pc);
            else if(op == RBC_DELETE_SUBSCR) emit_dict_mutate(out, inst, pc);
            else if(op == RBC_GET_ITER) emit_get_iter(out, inst, pc);
            else emit_helper_call(out, pc);
            if(out->failed || sljit_get_compiler_error(c) != SLJIT_SUCCESS) return false;
            continue;
        }
        switch(op) {
            case RBC_NOP: case RBC_SUPER_DATA: break;
            case RBC_MOVE:
                emit_copy_value(c, a, b);
                if(pc + 1 < code->code.length && out->ea->sites[pc + 1].fused &&
                   out->ea->sites[pc + 1].reg == a) {
                    emit_alias_move(out, pc, a, 0xFFFFu); /* the fused use reads b's bit */
                } else {
                    emit_alias_move(out, pc, a, b);
                }
                break;
            case RBC_CHECK_BOUND: emit_check_bound(out, a, pc); break;
            case RBC_NEG: emit_neg(out, inst, pc); break;
            case RBC_INVERT: emit_invert(out, inst, pc); emit_slow_path(out, pc); break;
            case RBC_UNPACK_SEQUENCE: emit_unpack(out, inst, pc); emit_slow_path(out, pc); break;
            case RBC_LIST_APPEND: emit_list_append(out, inst, pc); emit_slow_path(out, pc); break;
            case RBC_DICT_ADD: emit_dict_add(out, inst, pc); emit_slow_path(out, pc); break;
            case RBC_FLOORDIV: case RBC_MOD:
                emit_float_divmod(out, inst, pc); emit_slow_path(out, pc); break;
            case RBC_NOT:
                emit_truthy_input(out, b, pc);
                sljit_emit_op2u(c, SLJIT_SUB | SLJIT_SET_Z, SLJIT_R0, 0, SLJIT_IMM, 0);
                sljit_emit_op_flags(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_EQUAL);
                emit_store_bool(c, a, SLJIT_R0, 0);
                break;
            case RBC_LOAD_SUBSCR: case RBC_LOAD_SUBSCR_OP: case RBC_LOAD_SUBSCR_BRANCH: case RBC_STORE_SUBSCR:
                emit_list_subscr(out, inst, pc);
                emit_slow_path(out, pc);
                break;
            case RBC_LOAD_CONST: {
                const uint16_t index = RBC_BX(inst);
                const py_TValue* value = c11__at(py_TValue, &source->consts, index);
                emit_template(c, a, value);
                break;
            }
            case RBC_LOAD_NONE: emit_template(c, a, py_None()); break;
            case RBC_LOAD_NIL: emit_template(c, a, py_NIL()); break;
            case RBC_LOAD_I16: {
                py_TValue value = {0};
                py_newint(&value, (int16_t)RBC_BX(inst));
                emit_template(c, a, &value);
                break;
            }
            case RBC_LOAD_BOOL: {
                py_TValue value = {0};
                py_newbool(&value, b != 0);
                emit_template(c, a, &value);
                break;
            }
            case RBC_JUMP: emit_branch(out, pc, pc + RBC_SBX(inst)); break;
            case RBC_JUMP_IF_TRUE: case RBC_JUMP_IF_TRUE_OR_POP:
            case RBC_JUMP_IF_FALSE: case RBC_JUMP_IF_FALSE_OR_POP:
                emit_truthy_input(out, a, pc);
                emit_conditionally_branch(out,
                                           (op == RBC_JUMP_IF_TRUE || op == RBC_JUMP_IF_TRUE_OR_POP)
                                               ? SLJIT_NOT_EQUAL : SLJIT_EQUAL,
                                           SLJIT_R0, 0, SLJIT_IMM, 0,
                                           pc, pc + RBC_SBX(inst));
                break;
            case RBC_CMP_BRANCH: case RBC_CMP_I8_BRANCH: {
                if(pc + 1 >= code->code.length) return false;
                const RegBytecode ext = c11__getitem(RegBytecode, &code->code, pc + 1);
                emit_cmp_branch(out, op, inst, ext, pc);
                break;
            }
            case RBC_FOR_ITER: case RBC_FOR_RANGE:
                emit_range_iteration(out, inst, pc);
                break;
            case RBC_LOAD_GLOBAL: case RBC_LOAD_GLOBAL_IC: case RBC_LOAD_GLOBAL_CALL_IC:
                if(!emit_global_update(out, source, inst, pc)) emit_load_global(out, source, inst, pc);
                emit_slow_path(out, pc);
                break;
            case RBC_LOAD_NONLOCAL: case RBC_LOAD_NONLOCAL_IC: case RBC_LOAD_NONLOCAL_CALL_IC:
                /* Only a closure-free function makes this a plain global lookup. */
                ic_miss(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_MEM1(SLJIT_S1),
                                            RUN_FIELD(has_closure), SLJIT_IMM, 0), pc);
                emit_load_global(out, source, inst, pc);
                emit_slow_path(out, pc);
                break;
            case RBC_STORE_GLOBAL:
                emit_store_global(out, source, inst, pc);
                emit_slow_path(out, pc);
                break;
            case RBC_LOAD_ATTR: case RBC_LOAD_ATTR_IC: case RBC_LOAD_ATTR_OP_IC: case RBC_LOAD_ATTR_BRANCH_IC:
                emit_load_attr(out, inst, pc);
                emit_slow_path(out, pc);
                break;
            case RBC_STORE_ATTR: case RBC_STORE_ATTR_IC:
                emit_store_attr(out, inst, pc);
                emit_slow_path(out, pc);
                break;
            case RBC_LOAD_METHOD: case RBC_LOAD_METHOD_IC: case RBC_LOAD_METHOD_CALL_IC:
                emit_load_method(out, inst, pc);
                emit_slow_path(out, pc);
                break;
            case RBC_RETURN: emit_native_return(c, (sljit_sw)a); break;
            case RBC_RETURN_NONE: emit_native_return(c, TINYJIT_RETURN_NONE); break;
            default:
                /* No native implementation: let the interpreter execute it. */
                emit_side_exit(out, pc);
                break;
        }
        if(out->failed || sljit_get_compiler_error(c) != SLJIT_SUCCESS) return false;
    }
    emit_native_return(c, TINYJIT_RESUME_BASE + code->code.length - 1);
    if(!emit_exit_stubs(out)) return false;
    for(int pc = 0; pc < code->code.length; pc++) {
        out->resume[pc] = sljit_emit_label(c);
        if(out->resume[pc] == NULL) return false;
        /* Some object may exist here: the interpreter needs it for real. */
        if(out->materialize[pc]) emit_materialize_call(c);
        emit_native_return(c, TINYJIT_RESUME_BASE + pc);
    }
    for(int pc = 0; pc < code->code.length; pc++) {
        if(!site_calls_helper(code, out->kind, pc)) continue;
        out->error[pc] = sljit_emit_label(c);
        if(out->error[pc] == NULL) return false;
        emit_native_return(c, TINYJIT_ERROR_BASE + pc);
    }
    for(size_t i = 0; i < out->fix_count; i++) {
        TinyJitFixup* fixup = &out->fixes[i];
        struct sljit_label* label;
        switch(fixup->target) {
            case TINYJIT_TARGET_RESUME: label = out->resume[fixup->pc]; break;
            case TINYJIT_TARGET_ERROR: label = out->error[fixup->pc]; break;
            case TINYJIT_TARGET_SLOW: label = out->slow[fixup->pc]; break;
            default: label = out->blocks[fixup->pc]; break;
        }
        if(label == NULL) return false;
        sljit_set_label(fixup->jump, label);
    }
    return sljit_get_compiler_error(c) == SLJIT_SUCCESS;
}

/* ------------------------------------------------------------------------ */
/* Function compilation                                                      */
/* ------------------------------------------------------------------------ */

static void jit_trace_dump(const FuncDecl* decl, const RegCode* code, const uint8_t* kind,
                           const JitEaResult* ea) {
    if(!jit_trace_enabled()) return;
    jit_trace(decl, "nregs=%d length=%d", code->nregs, code->code.length);
    for(int pc = 0; pc < code->code.length; pc++) {
        const RegBytecode word = c11__getitem(RegBytecode, &code->code, pc);
        const RegOpcode op = RBC_OP(word);
        const JitEaSite* site = ea->sites != NULL ? &ea->sites[pc] : NULL;
        const char* how = site != NULL && site->action == JIT_EA_BUILD ? "  <virtual: allocation removed>"
                          : kind[pc] == TINYJIT_SITE_VIRTUAL ? "  <virtual: scalar use>"
                          : kind[pc] == TINYJIT_SITE_ISLAND ? "  <island>"
                          : kind[pc] == TINYJIT_SITE_FLOAT_ISLAND ? "  <float island>"
                          : kind[pc] == TINYJIT_SITE_EXIT  ? "  <side exit>"
                          : kind[pc] == TINYJIT_SITE_HELPER ? "  <helper call>"
                          : is_cached_op(op)               ? "  <shared IC + helper slow path>"
                                                           : "";
        fprintf(stderr, "    %4d  %-20s A=%-3u B=%-3u C=%-3u sBx=%-6d%s\n", pc,
                RegOpcode__name(op), RBC_A(word), RBC_B(word), RBC_C(word),
                RBC_SBX(word), how);
        if(ea->materialize != NULL && ea->materialize[pc])
            fprintf(stderr, "          <partial escape: materialize mask=0x%04x>\n", ea->materialize[pc]);
    }
}

/*
 * TINYPY_JIT_PERFMAP=<path> appends "address function pc opcode" for every
 * native bytecode block, so an external sampling profiler can attribute native
 * samples to bytecode (diagnostics only).
 */
static void jit_perfmap_write(const FuncDecl* decl, const RegCode* code,
                              struct sljit_label** blocks, void* executable, size_t size) {
    static int enabled = -1;
    static FILE* file = NULL;
    if(enabled < 0) {
        const char* path = getenv("TINYPY_JIT_PERFMAP");
        file = path != NULL && path[0] != '\0' ? fopen(path, "w") : NULL;
        enabled = file != NULL;
    }
    if(!enabled) return;
    fprintf(file, "%llx %s -1 <entry> %zu\n", (unsigned long long)(uintptr_t)executable,
            decl->code.name->data, size);
    for(int pc = 0; pc < code->code.length; pc++) {
        if(blocks[pc] == NULL) continue;
        fprintf(file, "%llx %s %d %s\n", (unsigned long long)sljit_get_label_addr(blocks[pc]),
                decl->code.name->data, pc,
                RegOpcode__name(RBC_OP(c11__getitem(RegBytecode, &code->code, pc))));
    }
    fflush(file);
    /* TEMPORARY (JIT work 2026-12-11): the machine code, for objdump -b binary. */
    const char* dump = getenv("TINYPY_JIT_CODEDUMP");
    if(dump != NULL) {
        char name[512];
        snprintf(name, sizeof(name), "%s.%llx.bin", dump, (unsigned long long)(uintptr_t)executable);
        FILE* out = fopen(name, "wb");
        if(out != NULL) {
            fwrite(executable, 1, size, out);
            fclose(out);
        }
    }
}

static TinyJitCode* compile_function_impl(const FuncDecl* decl, const RegCode* code,
                                         FrontendArena* arena) {
    if(code->nregs == 0 || code->nregs > TINYJIT_MAX_REGS ||
       code->code.length < 2 || code->code.length > TINYJIT_MAX_CODE ||
       code->source_ip.length != code->code.length ||
       code->runtime_sites.length != code->code.length) {
        jit_trace(decl, "rejected: shape (nregs=%d, length=%d)", code->nregs, code->code.length);
        return NULL;
    }
    uint8_t* kind = FrontendArena__calloc(arena, (size_t)code->code.length, sizeof(uint8_t));
    if(kind == NULL) return NULL;
    bool has_native_work = false;
    uint32_t side_exit_sites = 0;
    uint32_t shared_ic_sites = 0;
    uint32_t helper_call_sites = 0;
    for(int pc = 0; pc < code->code.length; pc++) {
        const RegBytecode word = c11__getitem(RegBytecode, &code->code, pc);
        const RegOpcode op = RBC_OP(word);
        kind[pc] = (uint8_t)classify_site(code, pc, op);
        if(kind[pc] == TINYJIT_SITE_EXIT) {
            side_exit_sites++;
        } else if(is_native_work(op) || is_cached_op(op) || is_helper_op(op) ||
                  kind[pc] == TINYJIT_SITE_ISLAND || kind[pc] == TINYJIT_SITE_FLOAT_ISLAND ||
                  kind[pc] == TINYJIT_SITE_HELPER) {
            /* A helper call keeps the rest of the function native. */
            has_native_work = true;
            if(kind[pc] == TINYJIT_SITE_HELPER) {
                helper_call_sites++;
            } else if(is_cached_op(op)) {
                shared_ic_sites++;
            }
        }
        const char* problem = NULL;
        if((is_range_iteration(op) || is_iter_helper_op(op)) && RBC_A(word) + 1u >= code->nregs) {
            problem = "FOR_ITER result register out of range";
        } else if((op == RBC_LOAD_METHOD || op == RBC_LOAD_METHOD_IC || op == RBC_LOAD_METHOD_CALL_IC) &&
                  (RBC_A(word) + 1u >= code->nregs || RBC_BX(word) >= decl->code.names.length)) {
            problem = "LOAD_METHOD operand out of range";
        } else if((op == RBC_CALL || op == RBC_CALL_IC) &&
                  RBC_A(word) + 2u + RBC_B(word) + 2u * RBC_C(word) > (unsigned)code->nregs) {
            problem = "CALL window out of range";
        } else if((op == RBC_STORE_ATTR || op == RBC_STORE_ATTR_IC) &&
                  RBC_A(word) + 1u >= code->nregs) {
            problem = "STORE_ATTR object register out of range";
        } else if((op == RBC_LOAD_GLOBAL || op == RBC_LOAD_GLOBAL_IC || op == RBC_LOAD_GLOBAL_CALL_IC ||
                   op == RBC_LOAD_NONLOCAL || op == RBC_LOAD_NONLOCAL_IC || op == RBC_LOAD_NONLOCAL_CALL_IC ||
                   op == RBC_STORE_GLOBAL) &&
                  RBC_BX(word) >= decl->code.names.length) {
            problem = "name index out of range";
        } else if(op == RBC_LOAD_CONST && RBC_BX(word) >= decl->code.consts.length) {
            problem = "constant index out of range";
        } else if(op == RBC_CMP_BRANCH || op == RBC_CMP_I8_BRANCH) {
            if(pc + 1 >= code->code.length ||
               RBC_OP(c11__getitem(RegBytecode, &code->code, pc + 1)) != RBC_SUPER_DATA) {
                problem = "malformed superinstruction";
            } else {
                kind[++pc] = TINYJIT_SITE_NATIVE; /* payload word */
            }
        }
        if(problem != NULL) {
            jit_trace(decl, "rejected: %s at pc=%d", problem, pc);
            return NULL;
        }
    }
    /* Escape analysis: allocations whose objects never escape are removed. */
    JitEaResult ea;
    const int64_t escape_t0 = time_monotonic_ns();
    /* Constructions inside loops that a native region builds itself (as virtual
     * objects, which may also live across iterations) are left out of escape
     * analysis: its virtual objects never enter regions. */
    uint8_t* skip_build = calloc((size_t)code->code.length + 1, 1);
    if(skip_build != NULL) {
        JitEaResult none;
        memset(&none, 0, sizeof(none));
        for(int pc = 0; pc < code->code.length; pc++) {
            const RegOpcode op = RBC_OP(c11__getitem(RegBytecode, &code->code, pc));
            if(op == RBC_BUILD_LIST || op == RBC_BUILD_TUPLE) {
                skip_build[pc] = region_owns_build(code, &decl->code, kind, &none, pc) ? 1u : 0u;
                continue;
            }
            RegionCallPlan plan;
            if(!is_region_call(op) ||
               !region_call_plan(code, &decl->code, kind, &none, pc, &plan) || plan.kind != CALL_CONSTRUCT)
                continue;
            bool looped = false;
            for(int q = pc; q < code->code.length && !looped; q += instruction_width(code, q)) {
                int targets[2];
                const int count = branch_targets(code, q, targets);
                for(int i = 0; i < count; i++) looped |= targets[i] <= plan.start;
            }
            skip_build[pc] = looped ? 1u : 0u;
        }
    }
    JitEa__analyze_except(code, &decl->code, &ea, factory_accepts_virtual, skip_build);
    free(skip_build);
    tinyjit_phase_ns[PHASE_ESCAPE] += time_monotonic_ns() - escape_t0;
    uint32_t virtual_sites = 0;
    for(int pc = 0; ea.sites != NULL && pc < code->code.length; pc++) {
        if(ea.sites[pc].action == JIT_EA_NONE) continue;
        if(kind[pc] == TINYJIT_SITE_EXIT) side_exit_sites--;
        if(kind[pc] == TINYJIT_SITE_HELPER) helper_call_sites--;
        kind[pc] = TINYJIT_SITE_VIRTUAL;
        if(ea.sites[pc].action == JIT_EA_BUILD) {
            virtual_sites++;
            has_native_work = true;
        }
    }
    jit_trace_dump(decl, code, kind, &ea);
    for(int i = 0; jit_trace_enabled() && i < ea.virtual_count; i++) {
        static const char* const names[] = {"tuple", "list", "object"};
        const JitEaVirtual* v = &ea.virtuals[i];
        int uses = 0;
        for(int pc = 0; pc < code->code.length; pc++) {
            const JitEaSite* site = &ea.sites[pc];
            if(site->action == JIT_EA_NONE || site->action == JIT_EA_BUILD) continue;
            for(int k = 0; k < site->count; k++) uses += site->virtual_index[k] == i;
        }
        jit_trace(decl, "virtual %d: %s at pc=%d, %d slots, %d uses, %d alias registers", i,
                  names[v->kind], v->build_pc, v->slot_count, uses, v->alias_count);
    }
    if(!has_native_work) {
        jit_trace(decl, "rejected: no native work");
        JitEa__dtor(&ea);
        return NULL;
    }

    TinyJitIsland* islands = NULL;
    int island_count = 0;
    uint32_t max_stack_bytes = 0;
    uint32_t colored_vregs = 0;
    uint32_t spilled_vregs = 0;
    uint32_t lir_instructions = 0;
    TinyJitCode* result = NULL;
    TinyJitEmitter out = {0};
    out.arena = arena;
    out.island_exits.arena = arena;
    uint8_t* covered = NULL;
    bool* entry = FrontendArena__calloc(arena, (size_t)code->code.length, sizeof(bool));
    if(entry == NULL || !native_entry_points(code, entry)) {
        jit_trace(decl, "rejected: invalid control flow");
        goto failure;
    }
    const int64_t islands_t0 = time_monotonic_ns();
    const bool islands_ok = prepare_lir_islands(code, &decl->code, entry, kind, &ea, &islands, &island_count,
                                                &max_stack_bytes, &colored_vregs, &spilled_vregs, &lir_instructions,
                                                arena);
    tinyjit_phase_ns[PHASE_ISLANDS] += time_monotonic_ns() - islands_t0;
    if(!islands_ok) {
        jit_trace(decl, "rejected: LIR island preparation failed");
        islands = NULL;
        island_count = 0;
        goto failure;
    }
    /* PCs emitted by an island or region other than its first. Their interior
     * is never a native entry, except side entries (which own a label). */
    covered = FrontendArena__calloc(arena, (size_t)code->code.length, 1);
    if(covered == NULL) goto failure;
    for(int i = 0; i < island_count; i++) {
        const TinyJitIsland* island = &islands[i];
        for(int pc = island->first_pc + 1; pc < island->last_pc; pc++) {
            if(island->member != NULL && !island->member[pc - island->first_pc]) continue;
            covered[pc] = 1;
            bool side = false;
            for(uint32_t k = 0; k < island->entry_count; k++) side |= island->entry_pcs[k] == pc;
            if(!side) entry[pc] = false; /* side entries keep their block-start status */
        }
    }
    /* Inlined callees keep extra values in a scratch area above the island slots. */
    for(int pc = 0; pc < code->code.length; pc++) {
        const RegOpcode op = RBC_OP(c11__getitem(RegBytecode, &code->code, pc));
        if(kind[pc] == TINYJIT_SITE_HELPER && (op == RBC_CALL || op == RBC_CALL_IC)) {
            out.inline_stack_base = (sljit_sw)((max_stack_bytes + 15u) & ~15u);
            out.inline_stack_size = TINYJIT_INLINE_STACK;
            max_stack_bytes = (uint32_t)out.inline_stack_base + TINYJIT_INLINE_STACK;
            break;
        }
    }
    if(max_stack_bytes > SLJIT_MAX_LOCAL_SIZE) {
        jit_trace(decl, "rejected: native frame too large (%u bytes)", max_stack_bytes);
        goto failure;
    }

    /* Allocated first: native code addresses result->validated[] directly. */
    result = calloc(1, sizeof(*result));
    if(result != NULL) result->source = &decl->code;
    out.code = code;
    out.kind = kind;
    out.ea = &ea;
    out.target = result;
    out.entry = entry;
    out.covered = covered;
    out.code_length = code->code.length;
    out.fix_capacity = (size_t)out.code_length * 16u;
    out.blocks = FrontendArena__calloc(arena, (size_t)out.code_length, sizeof(*out.blocks));
    out.resume = FrontendArena__calloc(arena, (size_t)out.code_length, sizeof(*out.resume));
    out.error = FrontendArena__calloc(arena, (size_t)out.code_length, sizeof(*out.error));
    out.slow = FrontendArena__calloc(arena, (size_t)out.code_length, sizeof(*out.slow));
    out.materialize = FrontendArena__calloc(arena, (size_t)out.code_length, sizeof(*out.materialize));
    out.fixes = FrontendArena__calloc(arena, out.fix_capacity, sizeof(*out.fixes));
    out.compiler = sljit_create_compiler(arena);
    if(result == NULL || out.blocks == NULL || out.resume == NULL || out.error == NULL ||
       out.slow == NULL || out.materialize == NULL ||
       out.fixes == NULL || out.compiler == NULL) goto failure;
    for(int pc = 0; ea.live != NULL && pc < out.code_length; pc++) out.materialize[pc] = ea.live[pc];
    for(int i = 0; i < ea.virtual_count; i++) {
        result->validated[i] = tinypy_current_vm->type_version; /* checked by the analysis */
    }

    /*
     * Integer arguments without the _R suffix are delivered by SLJIT directly in
     * saved registers: S0 = RegVM registers, S1 = TinyJitRun*, S2 = entry PC.
     */
    /* Callee-saved registers beyond S0-S2 only as far as an island's values
     * live in them (across a call): saving them costs every native entry. */
    sljit_s32 saveds = 3, fsaveds = 0;
    for(int i = 0; i < island_count; i++) {
        const sljit_s32 used = lir_saved_count(&islands[i].lir), fused = lir_fsaved_count(&islands[i].lir);
        if(used > saveds) saveds = used;
        if(fused > fsaveds) fsaveds = fused;
    }
    sljit_emit_enter(out.compiler, 0, SLJIT_ARGS3(W, P, P, W),
                     TINYJIT_LIR_GPRS | SLJIT_ENTER_FLOAT(TINYJIT_LIR_FPRS),
                     saveds | SLJIT_ENTER_FLOAT(fsaveds), (sljit_s32)max_stack_bytes);
    if(sljit_get_compiler_error(out.compiler) != SLJIT_SUCCESS) goto failure;
    /* Function entry uses PC 0; loop JIT requests enter at a hot loop header.
     * The PC moves to R0: S2 holds the fuel from here on (TINYJIT_FUEL). */
    sljit_emit_op1(out.compiler, SLJIT_MOV, SLJIT_R0, 0, SLJIT_S2, 0);
    sljit_emit_op1(out.compiler, SLJIT_MOV, TINYJIT_FUEL, 0, SLJIT_MEM1(SLJIT_S1), offsetof(TinyJitRun, fuel));
    for(int pc = 0; pc < code->code.length; pc++) {
        if(!entry[pc]) continue;
        if(!remember(&out, sljit_emit_cmp(out.compiler, SLJIT_EQUAL,
                    SLJIT_R0, 0, SLJIT_IMM, pc), pc, false)) goto failure;
    }
    /* Never guess a PC: an unknown entry leaves the interpreter state untouched. */
    sljit_emit_return(out.compiler, SLJIT_MOV, SLJIT_IMM, TINYJIT_NOT_ENTERED);
    if(sljit_get_compiler_error(out.compiler) != SLJIT_SUCCESS) goto failure;
    const int64_t emit_t0 = time_monotonic_ns();
    const bool emitted = emit_instructions(&out, code, &decl->code, islands, island_count);
    tinyjit_phase_ns[PHASE_EMIT] += time_monotonic_ns() - emit_t0;
    if(!emitted) goto failure;

    const int64_t generate_t0 = time_monotonic_ns();
    void* executable = sljit_generate_code(out.compiler, 0, NULL);
    tinyjit_phase_ns[PHASE_GENERATE] += time_monotonic_ns() - generate_t0;
    if(executable == NULL) goto failure;
    jit_perfmap_write(decl, code, out.blocks, executable,
                      (size_t)sljit_get_generated_code_size(out.compiler));
    result->regcode = code;
    result->source = &decl->code;
    result->executable = executable;
    result->executable_bytes = (size_t)sljit_get_generated_code_size(out.compiler);
    result->valid_entry_pc = malloc((size_t)code->code.length);
    result->futile = calloc((size_t)code->code.length, sizeof(uint8_t));
    if(result->valid_entry_pc == NULL || result->futile == NULL) {
        sljit_free_code(executable, NULL);
        free(result->valid_entry_pc);
        free(result->futile);
        result->valid_entry_pc = NULL;
        result->futile = NULL;
        goto failure;
    }
    result->ea = ea; /* ownership moves to the compiled code */
    ea.sites = NULL;
    ea.virtual_count = 0;
    /*
     * Islands are split at block starts, so no island interior is ever an
     * entry. Entering where the first instruction is a side exit would only
     * bounce straight back to the interpreter.
     */
    for(int pc = 0; pc < code->code.length; pc++) {
        result->valid_entry_pc[pc] = entry[pc] && kind[pc] != TINYJIT_SITE_EXIT ? 1 : 0;
    }
    result->lir_islands = (uint32_t)island_count;
    result->lir_instructions = lir_instructions;
    result->colored_vregs = colored_vregs;
    result->spilled_vregs = spilled_vregs;
    result->side_exit_sites = side_exit_sites;
    result->shared_ic_sites = shared_ic_sites;
    result->helper_call_sites = helper_call_sites;
    result->typed_sites = typed_site_count(code);
    for(int i = 0; i < island_count; i++) virtual_sites += islands[i].virtual_objects; /* regions' own */
    result->virtual_sites = virtual_sites;
    _Static_assert(sizeof(TinyJitEntry) == sizeof(void*), "Incompatible native code pointer");
    memcpy(&result->entry, &executable, sizeof(result->entry));
    /* The scalar tier recurses natively, past the memo table of a memoized function. */
    result->scalar = decl->memo_state != MEMO_OFF ? NULL : JitScalar__compile_with_arena(decl, code, arena);
    result->factory = analyze_factory(decl, code);
    if(result->factory != NULL) jit_trace(decl, "numeric factory: %u fields, %u operations",
                                         result->factory->field_count, result->factory->op_count);
    result->executable_bytes += JitScalar__size(result->scalar);
    if(strcmp(decl->code.name->data, "__init__") == 0 && decl->args.length > 0) {
        JitEaVirtual* plan = calloc(1, sizeof(*plan));
        if(plan != NULL && JitEa__analyze_init((FuncDecl*)decl, decl->args.length - 1, plan)) {
            plan->init_decl = (FuncDecl*)decl; /* owned by this code's FuncDecl */
            result->constructor = plan;
        } else free(plan);
    }
    sljit_free_compiler(out.compiler);
    free_exit_stubs(&out);
    free_lir_islands(islands, island_count);
    jit_trace(decl, "compiled: %zu bytes, %u LIR islands, %u shared-IC sites, "
              "%u helper calls, %u virtual allocations, %u side-exit sites",
              result->executable_bytes, result->lir_islands, result->shared_ic_sites,
              result->helper_call_sites, result->virtual_sites, result->side_exit_sites);
    return result;

failure:
    jit_trace(decl, "rejected: native emission failed (sljit error %d)",
              out.compiler != NULL ? (int)sljit_get_compiler_error(out.compiler) : -1);
    if(out.compiler != NULL) sljit_free_compiler(out.compiler);
    JitEa__dtor(&ea);
    if(result != NULL) {
        release_inlined(result);
        free(result->vplans);
    }
    free(result);
    free_exit_stubs(&out);
    free_lir_islands(islands, island_count);
    return NULL;
}

static TinyJitCode* compile_function(const FuncDecl* decl, const RegCode* code) {
    FrontendArena arena = {0};
    TinyJitCode* result = compile_function_impl(decl, code, &arena);
    FrontendArena__destroy(&arena);
    return result;
}

/*
 * Every listed TinyJitCode belongs to a live RegCode: RegJit__release_code()
 * removes entries before their RegCode is destroyed (native_release).
 */
static void release_code(TinyJitContext* context, TinyJitCode* code) {
    if(context != NULL && context->last == code) context->last = NULL;
    RegCode* regcode = (RegCode*)code->regcode;
    if(regcode != NULL && regcode->jit_code == code) regcode->jit_code = NULL;
    if(code->executable != NULL) sljit_free_code(code->executable, NULL);
    JitScalar__delete(code->scalar);
    free(code->constructor);
    free(code->factory);
    free(code->valid_entry_pc);
    free(code->futile);
    /*
     * Last: dropping the references to analyzed __init__ decls can free them,
     * which re-enters native_release() for their own code. This code is
     * already unlinked by then.
     */
    JitEa__dtor(&code->ea);
    release_inlined(code);
    free(code->vplans);
    free(code);
}

static uint64_t code_signature(const FuncDecl* decl, const RegCode* code) {
    XXH3_state_t state;
    XXH3_INITSTATE(&state);
    XXH3_64bits_reset(&state);
    XXH3_64bits_update(&state, &code->nregs, sizeof(code->nregs));
    XXH3_64bits_update(&state, &code->code.length, sizeof(code->code.length));
    XXH3_64bits_update(&state, code->code.data,
                      (size_t)code->code.length * sizeof(RegBytecode));
    XXH3_64bits_update(&state, &decl->code.consts.length,
                      sizeof(decl->code.consts.length));
    XXH3_64bits_update(&state, decl->code.consts.data,
                      (size_t)decl->code.consts.length * sizeof(py_TValue));
    return XXH3_64bits_digest(&state);
}

static bool native_compile(VM* vm, const RegJitCompileRequest* request, void* userdata) {
    TinyJitContext* context = userdata;
    if(context == NULL || request == NULL || request->decl == NULL || request->code == NULL)
        return false;
    jit_trace(request->decl, "compile request (%s, header_pc=%d)",
              request->kind == REG_JIT_COMPILE_LOOP ? "loop" : "function",
              (int)request->loop_header_pc);

    const uint64_t signature = code_signature(request->decl, request->code);
    /* The compiled function body also provides native loop-header entries. */
    for(TinyJitCode* existing = context->code; existing != NULL; existing = existing->next) {
        if(existing->regcode == request->code && existing->source == &request->decl->code &&
           existing->signature == signature)
            return true;
    }

    /* A recycled RegCode address must never retain stale executable code. */
    TinyJitCode** node = &context->code;
    while(*node != NULL) {
        if((*node)->regcode == request->code) {
            TinyJitCode* old = *node;
            /*
             * Still executing further up the C stack, so this RegCode is alive
             * and the signature differs only through quickening, which native
             * code handles anyway: keep it.
             */
            if(old->active != 0) return true;
            *node = old->next;
            context->generated_bytes -= old->executable_bytes;
            release_code(context, old);
            break;
        }
        node = &(*node)->next;
    }

    RegVM__prepare_jit_caches(request->code);
    const int64_t compile_t0 = time_monotonic_ns();
    /* A loop request runs on the frame executing it: its values are evidence
     * for sites the interpreter does not profile (region_store_list_site). */
    tinyjit_compile_frame = request->kind == REG_JIT_COMPILE_LOOP && vm != NULL ? vm->top_frame : NULL;
    TinyJitCode* compiled = compile_function(request->decl, request->code);
    tinyjit_compile_frame = NULL;
    tinyjit_phase_ns[PHASE_TOTAL] += time_monotonic_ns() - compile_t0;
    context->compile_requests++;
    if(compiled == NULL) return false;
    compiled->signature = signature;
    compiled->next = context->code;
    context->code = compiled;
    request->code->jit_code = compiled;
    context->compiled++;
    context->lir_islands += compiled->lir_islands;
    context->lir_instructions += compiled->lir_instructions;
    context->colored_vregs += compiled->colored_vregs;
    context->spilled_vregs += compiled->spilled_vregs;
    context->side_exit_sites += compiled->side_exit_sites;
    context->shared_ic_sites += compiled->shared_ic_sites;
    context->helper_call_sites += compiled->helper_call_sites;
    context->virtual_sites += compiled->virtual_sites;
    context->generated_bytes += compiled->executable_bytes;
    /* Bound executable memory even when Python functions are discarded. */
    while(context->generated_bytes > TINYJIT_CACHE_LIMIT_BYTES) {
        /* Evict the oldest inactive code; never the one just compiled. */
        TinyJitCode** victim = NULL;
        for(TinyJitCode** it = &context->code->next; *it != NULL; it = &(*it)->next) {
            if((*it)->active == 0) victim = it;
        }
        if(victim == NULL) break;
        TinyJitCode* oldest = *victim;
        *victim = oldest->next;
        context->generated_bytes -= oldest->executable_bytes;
        release_code(context, oldest);
    }
    return true;
}

static TinyJitCode* find_code(TinyJitContext* context, const RegCode* code,
                              const CodeObject* source) {
    (void)context;
    TinyJitCode* compiled = code->jit_code;
    return compiled != NULL && compiled->regcode == code && compiled->source == source
               ? compiled
               : NULL;
}

/*
 * Frame introspection (locals(), eval/exec with the frame's namespace): every
 * native activation running `frame` stores each virtual object into the
 * registers that name it. Later uses see the cleared alias bits and operate on
 * the real objects.
 */
static void native_force(VM* vm, py_Frame* frame, void* userdata) {
    (void)userdata;
    for(py_JitRoots* roots = vm->jit_roots; roots != NULL; roots = roots->prev) {
        if(roots->frame != frame || roots->owner == NULL) continue;
        TinyJitRun* run = roots->owner;
        materialize_all(run);
    }
}

static void native_release(VM* vm, RegCode* code, void* userdata) {
    (void)vm;
    TinyJitContext* context = userdata;
    if(context == NULL) return;
    for(TinyJitCode** node = &context->code; *node != NULL; node = &(*node)->next) {
        if((*node)->regcode == code) {
            TinyJitCode* old = *node;
            *node = old->next;
            context->generated_bytes -= old->executable_bytes;
            context->released++;
            release_code(context, old);
            return;
        }
    }
}

/*
 * An entry that keeps returning without completing a backedge or a return
 * (e.g. a loop whose body always side-exits) costs more than it saves.
 */
static void note_entry_outcome(TinyJitContext* context, TinyJitCode* compiled,
                               int32_t start_pc, bool useful) {
    if(useful) {
        compiled->futile[start_pc] = 0;
        return;
    }
    if(++compiled->futile[start_pc] >= TINYJIT_FUTILE_LIMIT) {
        compiled->valid_entry_pc[start_pc] = 0;
        context->disabled_entries++;
    }
}

/*
 * Compile `code` again with the type profile its helper steps recorded, in
 * place of `old` (not running anywhere). Returns the code to enter.
 */
static TinyJitCode* reprofile_code(TinyJitContext* context, py_Frame* frame, RegCode* code, TinyJitCode* old) {
    old->reprofile_due = 0;
    if(typed_site_count(code) <= old->typed_sites) {
        old->reprofiled = 1; /* the helpers are not about types: never again */
        return old;
    }
    const FuncDecl* decl = (const FuncDecl*)((const char*)old->source - offsetof(FuncDecl, code));
    RegVM__prepare_jit_caches(code);
    tinyjit_compile_frame = frame;
    const int64_t compile_t0 = time_monotonic_ns();
    TinyJitCode* fresh = compile_function(decl, code);
    tinyjit_compile_frame = NULL;
    tinyjit_phase_ns[PHASE_TOTAL] += time_monotonic_ns() - compile_t0;
    context->compile_requests++;
    if(fresh == NULL) return old;
    jit_trace(decl, "recompiled with the profile of %u helper steps", old->helper_steps);
    fresh->signature = old->signature;
    fresh->reprofiled = 1;
    for(TinyJitCode** node = &context->code; *node != NULL; node = &(*node)->next) {
        if(*node == old) {
            *node = old->next;
            break;
        }
    }
    context->generated_bytes -= old->executable_bytes;
    release_code(context, old);
    fresh->next = context->code;
    context->code = fresh;
    code->jit_code = fresh;
    context->compiled++;
    context->reprofiled++;
    context->generated_bytes += fresh->executable_bytes;
    return fresh;
}

static bool native_enter_at(VM* vm, py_Frame* frame, RegCode* code,
                            int32_t start_pc, RegJitExit* exit, void* userdata) {
    TinyJitContext* context = userdata;
    if(context == NULL || frame == NULL || code == NULL || exit == NULL ||
       frame->locals == NULL || code->nregs == 0 || code->nregs > TINYJIT_MAX_REGS ||
       start_pc < 0 || start_pc >= code->code.length) return false;
    TinyJitCode* compiled = find_code(context, code, frame->co);
    if(compiled != NULL && compiled->reprofile_due && compiled->active == 0)
        compiled = reprofile_code(context, frame, code, compiled);
    if(compiled == NULL || compiled->valid_entry_pc[start_pc] == 0) {
        exit->disable = true; /* permanent: tell the interpreter to stop asking */
        return false;
    }
    if(start_pc == 0 && compiled->scalar != NULL && JitScalar__call(compiled->scalar, vm, frame)) {
        context->entered++;
        context->completed++;
        context->scalar_returns++;
        exit->kind = REG_JIT_EXIT_RETURN;
        return true;
    }

    /*
     * Native code works in place on the frame's registers, which are always
     * precise, so the GC may run inside helper calls without seeing a
     * half-updated frame.
     */
    TinyJitRun run;
    run.fuel = TINYJIT_LOOP_FUEL;
    run.vm = vm;
    run.scratch = ((TinyJitContext*)userdata)->scratch;
    run.frame = frame;
    run.code = code;
    run.helper_calls = 0;
    run.caches = (RegInlineCache*)code->inline_caches.data;
    run.type_version = vm->type_version;
    run.globals = frame->globals != NULL && frame->globals->type == tp_module
                      ? PyObject__dict(frame->globals->_obj)
                      : NULL;
    run.builtins = vm->builtins != NULL && vm->builtins->type == tp_module
                       ? PyObject__dict(vm->builtins->_obj)
                       : NULL;
    run.has_closure = frame->p0 != NULL && frame->p0->type == tp_function &&
                      ((Function*)py_touserdata(frame->p0))->closure != NULL;
    if(compiled->ea.virtual_count > 0) memset(run.masks, 0, sizeof(run.masks));
    run.compiled = compiled;
    /* Components of scalar-replaced objects: GC roots for this activation only. */
    const int save_count = compiled->ea.save_count;
    py_TValue vsave[save_count > 0 ? save_count : 1];
    run.vsave = vsave;
    if(save_count > 0) {
        memset(vsave, 0, sizeof(py_TValue) * (size_t)save_count); /* nil */
        run.roots.values = vsave;
        run.roots.count = save_count;
        run.roots.frame = frame;
        run.roots.owner = &run;
        run.roots.prev = vm->jit_roots;
        vm->jit_roots = &run.roots;
    }
    context->entered++;
    compiled->active++;
    const sljit_sw result = compiled->entry(frame->locals, &run, start_pc);
    compiled->active--;
    if(save_count > 0) vm->jit_roots = run.roots.prev;
    /* Native work worth re-entering for: a loop iteration or a helper call. */
    const bool did_backedge = run.fuel != TINYJIT_LOOP_FUEL || run.helper_calls != 0;
    if(result >= TINYJIT_ERROR_BASE && result - TINYJIT_ERROR_BASE < code->code.length) {
        /* A helper raised: unwind exactly like the interpreter's REG_FAIL. */
        const int pc = (int)(result - TINYJIT_ERROR_BASE);
        frame->ip = c11__getitem(int32_t, &code->source_ip, pc);
        exit->kind = REG_JIT_EXIT_ERROR;
        context->helper_errors++;
        note_entry_outcome(context, compiled, start_pc, true);
        return true;
    }
    if(result >= 0 && result < code->nregs) {
        vm->last_retval = frame->locals[result];
        exit->kind = REG_JIT_EXIT_RETURN;
        context->completed++;
        note_entry_outcome(context, compiled, start_pc, true);
        return true;
    }
    if(result == TINYJIT_RETURN_NONE) {
        py_newnone(&vm->last_retval);
        exit->kind = REG_JIT_EXIT_RETURN;
        context->completed++;
        note_entry_outcome(context, compiled, start_pc, true);
        return true;
    }
    if(result >= TINYJIT_RESUME_BASE &&
       result - TINYJIT_RESUME_BASE < code->code.length) {
        const int pc = (int)(result - TINYJIT_RESUME_BASE);
        frame->ip = c11__getitem(int32_t, &code->source_ip, pc);
        exit->kind = REG_JIT_EXIT_RESUME;
        exit->resume_pc = pc;
        context->resumed++;
        context->resumed_at[RBC_OP(c11__getitem(RegBytecode, &code->code, pc))]++;
        note_entry_outcome(context, compiled, start_pc, did_backedge);
        return true;
    }
    return false;
}

static bool native_enter_function(VM* vm, py_Frame* frame, RegCode* code,
                                  RegJitExit* exit, void* userdata) {
    return native_enter_at(vm, frame, code, 0, exit, userdata);
}

static bool native_enter_loop(VM* vm, py_Frame* frame, RegCode* code,
                              int32_t header_pc, RegJitExit* exit, void* userdata) {
    return native_enter_at(vm, frame, code, header_pc, exit, userdata);
}

static bool native_construct(VM* vm, py_Type type, int argc, py_Ref argv) {
    if(vm->trace_info.func != NULL || vm->recursion_depth + 1 >= vm->max_recursion_depth
#if TINYPY_ENABLE_WATCHDOG
       || vm->watchdog_info.max_reset_time > 0
#endif
       ) return false;
    py_TypeInfo* ti = tinypy_typeinfo(type);
    if(ti->magics_version != vm->type_version) tinypy_tpresolvemagics(ti);
    if(ti->cached_init.type != tp_function) return false;
    Function* init = py_touserdata(&ti->cached_init);
    RegCode* rc = init->decl->regcode;
    if(init->cfunc != NULL || rc == NULL || rc->jit_code == NULL ||
       init->decl->args.length != argc + 1 || vm->stack.sp + rc->nregs + 2 > vm->stack.end)
        return false;
    TinyJitCode* code = rc->jit_code;
    JitEaVirtual* plan = code->constructor;
    if(plan == NULL) return false;
    if(code->constructor_shape == NULL || plan->type != type ||
       code->constructor_version != vm->type_version) {
        code->constructor_shape = NULL;
        plan->type = type;
        if(!JitEa__object_valid(plan)) return false;
        ShapeArena* arena = tinypy_type_shape_arena(type);
        Shape* shape = ShapeArena__root(arena);
        for(int i = 0; i < plan->field_count; i++)
            shape = ShapeArena__transition(arena, shape, plan->fields[i].name);
        code->constructor_shape = shape;
        code->constructor_version = vm->type_version;
    }
    py_newobject(&vm->last_retval, type, TINYPY_OBJ_SHAPED_SLOTS, 0);
    ShapeStorage* storage = ShapeObject__storage(vm->last_retval._obj);
    if(storage->capacity >= plan->field_count) {
        storage->shape = code->constructor_shape;
        for(int i = 0; i < plan->field_count; i++) {
            const JitEaField* field = &plan->fields[i];
            /* Fixed-size memcpy: GCC otherwise emits `rep movs` for this select-and-copy. */
            const py_TValue* src = field->component < 0 ? &field->constant : &argv[field->component];
            memcpy(&storage->values[i], src, sizeof(py_TValue));
        }
    } else {
        for(int i = 0; i < plan->field_count; i++) {
            const JitEaField* field = &plan->fields[i];
            py_setdict(&vm->last_retval, field->name,
                       field->component < 0 ? (py_Ref)&field->constant : &argv[field->component]);
        }
    }
    return true;
}

static const RegJitHooks kTinyJitHooks = {
    .compile = native_compile,
    .enter_function = native_enter_function,
    .enter_loop = native_enter_loop,
    .release = native_release,
    .force = native_force,
    .construct = native_construct,
    .call = native_call,
};

void TinyJit__attach(VM* vm) {
    if(vm == NULL || vm->regjit_hooks != NULL) return;
    TinyJitContext* context = calloc(1, sizeof(*context));
    {
        const char* stats_env = getenv("TINYPY_JIT_STATS");
        tinypy_jit_helper_stats = stats_env != NULL && stats_env[0] != '\0' && strcmp(stats_env, "0") != 0;
    }
    if(context != NULL) RegJit__set_hooks(vm, &kTinyJitHooks, context);
}

void TinyJit__detach(VM* vm) {
    if(vm == NULL || vm->regjit_hooks != &kTinyJitHooks) return;
    TinyJitContext* context = vm->regjit_userdata;
    RegJit__set_hooks(vm, NULL, NULL);
    if(context == NULL) return;

    const char* stats = getenv("TINYPY_JIT_STATS");
    if(stats != NULL && stats[0] != '\0' && strcmp(stats, "0") != 0) {
        fprintf(stderr,
                "[TinyPy SLJIT] compiled=%llu entered=%llu native_returns=%llu scalar_returns=%llu factory_returns=%llu "
                "resumes=%llu disabled_entries=%llu executable_bytes=%zu "
                "lir_islands=%llu lir_instructions=%llu "
                "colored_vregs=%llu spills=%llu shared_ic_sites=%llu helper_call_sites=%llu "
                "helper_errors=%llu side_exit_sites=%llu released=%llu reprofiled=%llu "
                "virtual_allocations=%llu materialized=%llu virtual_factory_returns=%llu\n",
                (unsigned long long)context->compiled,
                (unsigned long long)context->entered,
                (unsigned long long)context->completed,
                (unsigned long long)context->scalar_returns,
                (unsigned long long)context->factory_returns,
                (unsigned long long)context->resumed,
                (unsigned long long)context->disabled_entries,
                context->generated_bytes,
                (unsigned long long)context->lir_islands,
                (unsigned long long)context->lir_instructions,
                (unsigned long long)context->colored_vregs,
                (unsigned long long)context->spilled_vregs,
                (unsigned long long)context->shared_ic_sites,
                (unsigned long long)context->helper_call_sites,
                (unsigned long long)context->helper_errors,
                (unsigned long long)context->side_exit_sites,
                (unsigned long long)context->released,
                (unsigned long long)context->reprofiled,
                (unsigned long long)context->virtual_sites,
                (unsigned long long)context->materialized,
                (unsigned long long)context->virtual_factory_returns);
        {
            /* The opcodes native code most often hands back to the interpreter. */
            int order[RBC__COUNT];
            for(int i = 0; i < RBC__COUNT; i++) order[i] = i;
            for(int i = 1; i < RBC__COUNT; i++) {
                int j = i;
                while(j > 0 && context->resumed_at[order[j - 1]] < context->resumed_at[order[j]]) {
                    int tmp = order[j]; order[j] = order[j - 1]; order[j - 1] = tmp; j--;
                }
            }
            for(int i = 0; i < RBC__COUNT && i < 16 && context->resumed_at[order[i]] != 0; i++) {
                fprintf(stderr, "[TinyPy SLJIT] resumed at %-24s %llu\n", RegOpcode__name((RegOpcode)order[i]),
                        (unsigned long long)context->resumed_at[order[i]]);
            }
        }
        {
            int order[RBC__COUNT];
            for(int i = 0; i < RBC__COUNT; i++) order[i] = i;
            for(int i = 1; i < RBC__COUNT; i++) {
                int j = i;
                while(j > 0 && tinypy_jit_helper_calls[order[j - 1]] < tinypy_jit_helper_calls[order[j]]) {
                    int tmp = order[j]; order[j] = order[j - 1]; order[j - 1] = tmp; j--;
                }
            }
            for(int i = 0; i < RBC__COUNT && i < 20 && tinypy_jit_helper_calls[order[i]] != 0; i++) {
                fprintf(stderr, "[TinyPy SLJIT] helper calls %-24s %llu\n", RegOpcode__name((RegOpcode)order[i]),
                        (unsigned long long)tinypy_jit_helper_calls[order[i]]);
            }
        }
        const int64_t* t = tinyjit_phase_ns;
        const int64_t mir_build = t[PHASE_ISLANDS] - t[PHASE_OPTIMIZE] - t[PHASE_LOWER] - t[PHASE_REGALLOC];
        fprintf(stderr,
                "[TinyPy SLJIT] compile time: %.3f ms for %llu requests (escape %.3f, region/island MIR build %.3f, "
                "MIR optimize %.3f, MIR->LIR %.3f, regalloc %.3f, emit %.3f of which inlining %.3f, "
                "sljit generate %.3f, other %.3f)\n",
                t[PHASE_TOTAL] / 1e6, (unsigned long long)context->compile_requests, t[PHASE_ESCAPE] / 1e6,
                mir_build / 1e6, t[PHASE_OPTIMIZE] / 1e6, t[PHASE_LOWER] / 1e6, t[PHASE_REGALLOC] / 1e6,
                t[PHASE_EMIT] / 1e6, t[PHASE_INLINE] / 1e6, t[PHASE_GENERATE] / 1e6,
                (t[PHASE_TOTAL] - t[PHASE_ESCAPE] - t[PHASE_ISLANDS] - t[PHASE_EMIT] - t[PHASE_GENERATE]) / 1e6);
    }
    /*
     * Two passes: freeing one code can drop the last reference to a FuncDecl
     * whose RegCode owns another listed code, so every RegCode link is cut
     * before anything is freed.
     */
    for(TinyJitCode* code = context->code; code != NULL; code = code->next) {
        RegCode* regcode = (RegCode*)code->regcode;
        if(regcode != NULL && regcode->jit_code == code) regcode->jit_code = NULL;
        code->regcode = NULL;
    }
    TinyJitCode* code = context->code;
    context->code = NULL;
    while(code != NULL) {
        TinyJitCode* next = code->next;
        release_code(NULL, code);
        code = next;
    }
    free(context);
}
