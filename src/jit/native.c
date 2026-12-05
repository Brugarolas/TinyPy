/*
 * TinyPy native baseline JIT: RegVM register bytecode -> SLJIT machine code.
 *
 * Compilation model
 * -----------------
 * A function is compiled once it (or one of its loops) becomes hot. Native code
 * operates directly on the frame's RegVM registers (py_TValue array in S0), so
 * the interpreter and native code always share one precise state:
 *
 *  - straight-line numeric arithmetic/comparisons form LIR "islands" that are
 *    register-allocated with the graph-coloring allocator; every result is
 *    written back immediately (SYNC_STATE), so any guard can resume RegVM at
 *    the failing bytecode without reconstructing anything;
 *  - control flow, constants, moves and range iteration are emitted directly;
 *  - globals and attributes run natively through the RegVM's inline caches;
 *  - CALL and LOAD_METHOD call back into the RegVM's own implementation
 *    (the RegVM__jit_step_fn() helpers) and continue natively after
 *    the callee returns; an exception leaves through a precise error exit;
 *  - exact-list loads/stores have guarded native paths and generic helpers;
 *  - every other opcode is a side exit: native code returns to the interpreter
 *    at that PC, which executes it and later re-enters native code at the next
 *    hot loop header. A function is therefore never rejected just because it
 *    contains an unsupported operation somewhere.
 *
 * Helper calls may run arbitrary Python code (and the GC). That is safe because
 * no value lives only in a machine register across a helper call: every result
 * is already stored in the frame's registers, and the per-entry state that the
 * callee may invalidate (inline cache array, type_version) is refreshed by the
 * helper wrapper before native code continues.
 *
 * Native entries happen at PC 0 (function entry) or at loop headers. Entries
 * that repeatedly return without doing native work are disabled at runtime.
 */
#include "tinypy/jit/native.h"

#include "tinypy/interpreter/jitbridge.h"
#include "tinypy/interpreter/regbytecode.h"
#include "tinypy/interpreter/regprofile.h"
#include "tinypy/interpreter/regvm.h"
#include "tinypy/interpreter/regvm_slow.h"
#include "tinypy/interpreter/shape.h"
#include "tinypy/interpreter/typeinfo.h"
#include "tinypy/interpreter/types.h"
#include "tinypy/objects/namedict.h"
#include "tinypy/jit/escape.h"
#include "tinypy/jit/lir.h"
#include "tinypy/jit/backend.h"
#include "tinypy/jit/optimizer.h"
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

#if !defined(PK_ENABLE_JIT) || !PK_ENABLE_JIT
#error "native.c must be compiled only when PK_ENABLE_JIT=1"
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
#define TINYJIT_LIR_FPRS 6
#define TINYJIT_LIR_RESERVED_FPRS 2
#define TINYJIT_RESUME_BASE 8192
#define TINYJIT_ERROR_BASE 16384
#define TINYJIT_RETURN_NONE 256
#define TINYJIT_NOT_ENTERED (-1)
#define TINYJIT_LOOP_FUEL 4096
#define TINYJIT_FUTILE_LIMIT 32
#define TINYJIT_CACHE_LIMIT_BYTES ((size_t)32 * 1024 * 1024)
#define TINYJIT_MAX_INLINED 16
#define RUN_FIELD(field) ((sljit_sw)offsetof(TinyJitRun, field))
#define RUN_MASK(index) (RUN_FIELD(masks) + (sljit_sw)(index) * (sljit_sw)sizeof(sljit_sw))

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
} TinyJitRun;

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
    /* Scalar-replaced allocations and the type_version each object virtual was
     * last validated at (read by native code). */
    JitEaResult ea;
    uint64_t validated[JIT_EA_MAX_VIRTUALS];
    /* Callees inlined at call sites (guarded by identity); referenced while this code lives. */
    FuncDecl* inlined[TINYJIT_MAX_INLINED];
    uint32_t inlined_count;
    struct TinyJitCode* next;
} TinyJitCode;

typedef struct TinyJitContext {
    TinyJitCode* code;
    TinyJitCode* last; /* most recently entered code: hot loops hit this cache */
    uint64_t compiled;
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
    uint64_t virtual_sites;   /* allocations compiled as scalar-replaced objects */
    uint64_t materialized;    /* virtual objects created for real (deopt/force) */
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

typedef struct TinyJitEmitter {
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
    int code_length;
    bool failed;
    const RegCode* code;
    const uint8_t* kind; /* TinyJitSiteKind per PC */
    const bool* entry;   /* block starts (branch targets, loop headers) */
} TinyJitEmitter;

/* Each island is a straight-line numeric region with its own SSA LIR and RA. */
typedef struct TinyJitIsland {
    int first_pc;
    int last_pc;
    JitLirFunction lir;
    JitRegAllocStats stats;
    uint32_t physical_vregs;
} TinyJitIsland;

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
    return op == RBC_ADD_I8 || op == RBC_SUB_I8 || op == RBC_MUL_I8;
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
        case RBC_ADD: case RBC_ADD_INT: case RBC_ADD_NUM: case RBC_ADD_I8: return JIT_LIR_ADD_I64;
        case RBC_SUB: case RBC_SUB_INT: case RBC_SUB_NUM: case RBC_SUB_I8: return JIT_LIR_SUB_I64;
        case RBC_MUL: case RBC_MUL_INT: case RBC_MUL_NUM: case RBC_MUL_I8: return JIT_LIR_MUL_I64;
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

static bool is_range_iteration(RegOpcode op) {
    return op == RBC_FOR_ITER || op == RBC_FOR_RANGE;
}

/* Container iteration: a RegVM helper advances the iterator, native code branches. */
static bool is_iter_helper_op(RegOpcode op) {
    switch(op) {
        case RBC_FOR_LIST: case RBC_FOR_TUPLE: case RBC_FOR_DICT: case RBC_FOR_STR:
        case RBC_FOR_GENERATOR: case RBC_FOR_ARRAY2D:
            return true;
        default: return false;
    }
}

/* Opcodes executed by calling back into the RegVM without leaving native code. */
static bool is_helper_op(RegOpcode op) {
    switch(op) {
        case RBC_CALL: case RBC_CALL_IC:
        case RBC_POW: case RBC_INVERT: case RBC_UNPACK_EX:
        case RBC_LOAD_SUBSCR: case RBC_STORE_SUBSCR: case RBC_UNPACK_SEQUENCE:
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
        case RBC_LOAD_GLOBAL: case RBC_LOAD_GLOBAL_IC:
        case RBC_LOAD_NONLOCAL: case RBC_LOAD_NONLOCAL_IC:
        case RBC_STORE_GLOBAL:
        case RBC_LOAD_ATTR: case RBC_LOAD_ATTR_IC:
        case RBC_STORE_ATTR: case RBC_STORE_ATTR_IC:
        case RBC_LOAD_METHOD: case RBC_LOAD_METHOD_IC:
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
        case RBC_ADD: case RBC_ADD_INT: case RBC_ADD_NUM: case RBC_ADD_I8: return JIT_LIR_ADD_F64;
        case RBC_SUB: case RBC_SUB_INT: case RBC_SUB_NUM: case RBC_SUB_I8: return JIT_LIR_SUB_F64;
        case RBC_MUL: case RBC_MUL_INT: case RBC_MUL_NUM: case RBC_MUL_I8: return JIT_LIR_MUL_F64;
        case RBC_TRUEDIV: return JIT_LIR_DIV_F64;
        default: return is_compare(op) ? JIT_LIR_CMP_F64 : JIT_LIR__COUNT;
    }
}

/* Specialize only observed exact numeric types; bool/subclasses use Python dispatch. */
static bool profile_float_inputs(const RegCode* code, int pc, RegOpcode op, py_Type types[2]) {
    if(float_binary_lir(op) == JIT_LIR__COUNT && op != RBC_FLOORDIV && op != RBC_MOD) return false;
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

static TinyJitSiteKind classify_site(const RegCode* code, int pc, RegOpcode op) {
    py_Type numeric_types[2];
    if(profile_float_inputs(code, pc, op, numeric_types))
        return op == RBC_FLOORDIV || op == RBC_MOD ? TINYJIT_SITE_NATIVE : TINYJIT_SITE_FLOAT_ISLAND;
    if(op == RBC_TRUEDIV) return TINYJIT_SITE_HELPER;
    if(op == RBC_LOAD_SUBSCR || op == RBC_STORE_SUBSCR) return TINYJIT_SITE_NATIVE;
    if(op == RBC_INVERT || op == RBC_UNPACK_SEQUENCE || op == RBC_LIST_APPEND || op == RBC_DICT_ADD)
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
static sljit_s32 lir_phys_reg(JitLirOperand operand) {
    if(operand.kind == JIT_LIR_OPERAND_PREG &&
       operand.as.preg.bank == JIT_PHYS_FPR_SCRATCH &&
       operand.as.preg.index >= TINYJIT_LIR_RESERVED_FPRS &&
       operand.as.preg.index < TINYJIT_LIR_FPRS) return SLJIT_FR(operand.as.preg.index);
    if(operand.kind != JIT_LIR_OPERAND_PREG ||
       operand.as.preg.bank != JIT_PHYS_GPR_SCRATCH ||
       operand.as.preg.index < TINYJIT_LIR_RESERVED_GPRS ||
       operand.as.preg.index >= TINYJIT_LIR_GPRS) return -1;
    return SLJIT_R(operand.as.preg.index);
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
 * Model the unboxed dataflow of a numeric island in LIR. Every result is
 * written back immediately, so an overflow/type exit can resume RegVM with
 * precisely the state before the failing bytecode. SSA values are also kept
 * available for later instructions within this island: coloring can eliminate
 * redundant reloads without making GC-visible roots depend on native regs.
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
 * are SSA, while every bytecode result still has a precise interpreter home. */
static JitOpcode numeric_mir_opcode(RegOpcode op, bool floating) {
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

/* Preserve immediate operands (especially constant divisors) through MIR lowering.
 * Floating constants retain real FPR definitions; no integer-to-double rounding
 * or NaN/signed-zero canonicalization is performed here. */
static void island_immediates(JitLirFunction* lir) {
    JitLirBlock* block = jit_lir_block(lir, 0);
    c11__foreach(JitLirInst, &block->insts, constant) {
        if(constant->removed || constant->op != JIT_LIR_CONST_I64 || constant->defs.count != 1)
            continue;
        JitLirOperand def = jit_lir_inst_defs(lir, constant)[0];
        if(def.kind != JIT_LIR_OPERAND_VREG) continue;
        JitLirOperand imm = jit_lir_imm_i64(constant->imm.i64, def.type);
        c11__foreach(JitLirInst, &block->insts, inst) {
            if(inst->removed) continue;
            for(uint32_t i = 0; i < inst->uses.count; i++) {
                JitLirOperand* use = c11__at(JitLirOperand, &lir->operands, inst->uses.offset + i);
                if(use->kind == JIT_LIR_OPERAND_VREG && use->as.vreg == def.as.vreg) *use = imm;
            }
        }
        constant->removed = true;
    }
}

static bool build_lir_island(TinyJitIsland* island, const RegCode* code, const bool* entry,
                             int first, int last, bool floating) {
    island->first_pc = first;
    island->last_pc = last;
    JitRegion region;
    jit_region_init(&region, JIT_REGION_FUNCTION, code, first, -1);
    JitBlockId block = jit_region_add_block(&region, 1u, JIT_BLOCK_ENTRY);
    region.entry_block = block;
    JitBuilder builder;
    jit_builder_init(&builder, &region, block);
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
        if(op == RBC_LOAD_I16 && !floating) {
            cache[dst] = jit_builder_const_i64(&builder, RBC_SBX(word));
            cache_types[dst] = tp_int;
            mir_store_register(&builder, cache[dst], dst, 0, 0);
            continue;
        }
        if(op == RBC_MOVE) {
            if(dst >= code->nregs || lhs >= code->nregs || cache[lhs] == JIT_INVALID_VALUE)
                goto mir_done;
            unsigned kind = floating ? (cache_types[lhs] == tp_float ? 2u : 3u) : 0u;
            mir_store_register(&builder, cache[lhs], dst, kind, lhs);
            cache[dst] = cache[lhs];
            cache_types[dst] = cache_types[lhs];
            continue;
        }
        py_Type input_types[2] = {tp_int, tp_int};
        if(floating && !profile_float_inputs(code, pc, op, input_types)) goto mir_done;
        int64_t divisor = 0;
        bool const_divisor = island_const_divisor(code, entry, first, pc, op, rhs, &divisor);
        bool immediate = is_arith_i8(op) || is_compare_i8(op) || const_divisor;
        if(dst >= code->nregs || lhs >= code->nregs || (!immediate && rhs >= code->nregs))
            goto mir_done;
        unsigned regs[2] = {lhs, rhs};
        JitValueId inputs[2];
        for(int i = 0; i < (immediate ? 1 : 2); i++) {
            unsigned reg = regs[i];
            if(cache[reg] == JIT_INVALID_VALUE || cache_types[reg] != input_types[i]) {
                JitImmediate expected = {.u32 = (uint32_t)input_types[i]};
                cache[reg] = jit_builder_emit_value(&builder, JIT_OP_GUARDED_REG, type,
                                                     NULL, 0, expected, reg);
                cache_types[reg] = input_types[i];
            }
            inputs[i] = cache[reg];
        }
        if(immediate) {
            int64_t value = const_divisor ? divisor : (int8_t)rhs;
            inputs[1] = floating ? jit_builder_const_f64(&builder, (double)value)
                                 : jit_builder_const_i64(&builder, value);
        }
        JitOpcode mir_op = numeric_mir_opcode(op, floating);
        if(mir_op == JIT_OP_NOP) goto mir_done;
        JitTypeInfo result_type = is_compare(op) ? jit_type_exact(JIT_TYPE_BOOL, JIT_KNOWN_BOOL) : type;
        JitImmediate zero = {0};
        JitValueId result = jit_builder_emit_value(&builder, mir_op, result_type, inputs, 2, zero, 0);
        mir_store_register(&builder, result, dst, is_compare(op) ? 1u : floating ? 2u : 0u, 0);
        cache[dst] = is_compare(op) ? JIT_INVALID_VALUE : result;
        cache_types[dst] = floating ? tp_float : tp_int;
    }
    {
        JitImmediate zero = {0};
        jit_builder_emit(&builder, JIT_OP_RETURN, jit_type_unknown(JIT_TYPE_VOID), NULL, 0, zero, 0);
        JitOptimizer optimizer;
        jit_optimizer_init(&optimizer);
        jit_optimizer_add_default_pipeline(&optimizer);
        char reason[256];
        built = jit_optimizer_run(&optimizer, &region, reason, sizeof(reason));
        jit_optimizer_destroy(&optimizer);
        if(!built) {
            jit_trace(NULL, "MIR pc=%d optimization failed: %s", first, reason);
            goto mir_done;
        }
        unsigned remaining = 0;
        c11__foreach(JitInst, &region.insts, inst) if(!inst->removed) remaining++;
        jit_trace(NULL, "MIR pc=%d..%d: %d -> %u instructions", first, last,
                  region.insts.length, remaining);
        JitBackendOptions options;
        jit_backend_options_init(&options);
        options.tvalue_size = (uint32_t)sizeof(py_TValue);
        JitBackendError error;
        built = jit_lower_mir_to_lir(&region, &options, &island->lir, NULL, &error);
        if(!built) jit_trace(NULL, "MIR pc=%d lowering failed: %s", first, error.message);
    }
mir_done:
    jit_region_destroy(&region);
    if(!built) return false;
    JitLirFunction* lir = &island->lir;
    island_immediates(lir);
    char error[256];
    if(!jit_lir_verify(lir, error, sizeof(error))) {
        jit_trace(NULL, "island pc=%d verification failed: %s", first, error);
        return false;
    }
    JitGraphColorConfig config;
    jit_graph_color_config_init(&config);
    config.gpr_scratch_count = TINYJIT_LIR_GPRS;
    config.reserved_gpr_scratch = TINYJIT_LIR_RESERVED_GPRS; /* R0/R1: emitter temporaries */
    config.gpr_saved_count = 3;
    config.reserved_gpr_saved = 3; /* S0-S2 hold registers, run state, entry PC. */
    config.fpr_scratch_count = TINYJIT_LIR_FPRS;
    config.reserved_fpr_scratch = TINYJIT_LIR_RESERVED_FPRS;
    config.fpr_saved_count = 0;
    config.tvalue_size = (uint32_t)sizeof(py_TValue);
    config.tvalue_alignment = (uint32_t)_Alignof(py_TValue);
    config.stack_alignment = 16;
    JitRegAllocResult result;
    jit_regalloc_result_init(&result);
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
    return true;
}

static void free_lir_islands(TinyJitIsland* islands, int count) {
    if(islands == NULL) return;
    for(int i = 0; i < count; i++) jit_lir_destroy(&islands[i].lir);
    free(islands);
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

static bool prepare_lir_islands(const RegCode* code, const bool* entry, const uint8_t* kind,
                                TinyJitIsland** result,
                                int* island_count, uint32_t* max_stack,
                                uint32_t* colored, uint32_t* spilled,
                                uint32_t* lir_instructions) {
    const int length = code->code.length;
    TinyJitIsland* islands = calloc((size_t)length, sizeof(*islands));
    if(islands == NULL) return false;
    int count = 0;
    for(int pc = 0; pc < length;) {
        RegOpcode op = RBC_OP(c11__getitem(RegBytecode, &code->code, pc));
        if(op == RBC_CMP_BRANCH || op == RBC_CMP_I8_BRANCH) {
            pc += 2; /* never treat the payload word as an instruction */
            continue;
        }
        if(kind[pc] != TINYJIT_SITE_ISLAND && kind[pc] != TINYJIT_SITE_FLOAT_ISLAND) {
            pc++;
            continue;
        }
        bool floating = kind[pc] == TINYJIT_SITE_FLOAT_ISLAND;
        int first = pc;
        if(kind[pc] == TINYJIT_SITE_ISLAND) {
            const int floor = count == 0 ? 0 : islands[count - 1].last_pc;
            while(first > floor && !entry[first] &&
                  !(first >= 2 &&
                    (RBC_OP(c11__getitem(RegBytecode, &code->code, first - 2)) == RBC_CMP_BRANCH ||
                     RBC_OP(c11__getitem(RegBytecode, &code->code, first - 2)) == RBC_CMP_I8_BRANCH)) &&
                  RBC_OP(c11__getitem(RegBytecode, &code->code, first - 1)) == RBC_LOAD_I16)
                first--;
        }
        bool numeric[TINYJIT_MAX_REGS] = {false};
        do {
            const RegBytecode word = c11__getitem(RegBytecode, &code->code, pc);
            const RegOpcode current = RBC_OP(word);
            if(current == RBC_MOVE) {
                numeric[RBC_A(word)] = numeric[RBC_B(word)];
            } else if(current == RBC_LOAD_I16) {
                numeric[RBC_A(word)] = true;
            } else if(current != RBC_NOP) {
                numeric[RBC_B(word)] = true;
                int64_t divisor;
                if(!is_arith_i8(current) && !is_compare_i8(current) &&
                   !island_const_divisor(code, entry, first, pc, current, RBC_C(word), &divisor))
                    numeric[RBC_C(word)] = true;
                numeric[RBC_A(word)] = !is_compare(current);
            }
            pc++;
            if(pc >= length || pc - first >= TINYJIT_LIR_MAX_ISLAND || entry[pc]) break;
            const RegBytecode next = c11__getitem(RegBytecode, &code->code, pc);
            if(kind[pc] != (floating ? TINYJIT_SITE_FLOAT_ISLAND : TINYJIT_SITE_ISLAND) &&
               RBC_OP(next) != RBC_NOP &&
               !(RBC_OP(next) == RBC_LOAD_I16 && !floating) &&
               !(RBC_OP(next) == RBC_MOVE && numeric[RBC_B(next)])) break;
        } while(true);
        TinyJitIsland* island = &islands[count];
        if(!build_lir_island(island, code, entry, first, pc,
                             floating)) {
            free_lir_islands(islands, count + 1);
            return false;
        }
        *max_stack = *max_stack > island->lir.local_stack_size
                         ? *max_stack : island->lir.local_stack_size;
        *colored += island->physical_vregs;
        *spilled += island->stats.spilled_vregs;
        *lir_instructions += (uint32_t)c11__at(JitLirBlock, &island->lir.blocks, 0)->insts.length;
        count++;
    }
    *island_count = count;
    *result = islands;
    return true;
}

/* Convert a physically allocated LIR operand to SLJIT's source addressing. */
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
static void emit_divmod(TinyJitEmitter* out, JitLirOpcode op, sljit_s32 dst,
                        sljit_s32 lhs, sljit_sw lhsw, sljit_s32 rhs, sljit_sw rhsw, int pc) {
    struct sljit_compiler* c = out->compiler;
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, rhs, rhsw);
    remember(out, sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R1, 0, SLJIT_IMM, 0), pc, true);
    remember(out, sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R1, 0, SLJIT_IMM, INT64_MIN), pc, true);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, lhs, lhsw);
    remember(out, sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, INT64_MIN), pc, true);
    /* Only R0, R1 and SLJIT's private temporary are touched; colored values survive. */
    sljit_emit_op0(c, SLJIT_DIVMOD_SW); /* R0 = truncated quotient, R1 = remainder */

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
    sljit_emit_op1(c, SLJIT_MOV, dst, 0, op == JIT_LIR_DIV_I64 ? SLJIT_R0 : SLJIT_R1, 0);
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
 * division. INT64_MIN still deoptimizes, exactly like emit_divmod(). Powers of
 * two are a shift / mask (two's complement already rounds toward -inf); other
 * divisors use a multiply-high by a magic number for the truncated quotient,
 * then the usual floor correction. Only R0/R1 are used as temporaries.
 */
static void emit_divmod_const(TinyJitEmitter* out, JitLirOpcode op, sljit_s32 dst,
                              sljit_s32 lhs, sljit_sw lhsw, int64_t d, int pc) {
    struct sljit_compiler* c = out->compiler;
    const bool div = op == JIT_LIR_DIV_I64;
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, lhs, lhsw);
    remember(out, sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, INT64_MIN), pc, true);
    if(d == 1) {
        sljit_emit_op1(c, SLJIT_MOV, dst, 0, div ? SLJIT_R0 : SLJIT_IMM, 0);
        return;
    }
    if((d & (d - 1)) == 0) {
        int k = 0;
        while((INT64_C(1) << k) != d) k++;
        if(div) sljit_emit_op2(c, SLJIT_ASHR, dst, 0, SLJIT_R0, 0, SLJIT_IMM, k);
        else sljit_emit_op2(c, SLJIT_AND, dst, 0, SLJIT_R0, 0, SLJIT_IMM, (sljit_sw)(d - 1));
        return;
    }
    int64_t magic;
    int shift;
    divisor_magic(d, &magic, &shift);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_IMM, (sljit_sw)magic);
    sljit_emit_op0(c, SLJIT_LMUL_SW); /* R1:R0 = n * magic */
    if(magic < 0) sljit_emit_op2(c, SLJIT_ADD, SLJIT_R1, 0, SLJIT_R1, 0, lhs, lhsw);
    if(shift > 0) sljit_emit_op2(c, SLJIT_ASHR, SLJIT_R1, 0, SLJIT_R1, 0, SLJIT_IMM, shift);
    sljit_emit_op2(c, SLJIT_LSHR, SLJIT_R0, 0, lhs, lhsw, SLJIT_IMM, 63);
    sljit_emit_op2(c, SLJIT_ADD, SLJIT_R1, 0, SLJIT_R1, 0, SLJIT_R0, 0); /* truncated q */
    sljit_emit_op2(c, SLJIT_MUL, SLJIT_R0, 0, SLJIT_R1, 0, SLJIT_IMM, (sljit_sw)d);
    sljit_emit_op2(c, SLJIT_SUB, SLJIT_R0, 0, lhs, lhsw, SLJIT_R0, 0); /* truncated r */
    struct sljit_jump* floor_ok = sljit_emit_cmp(c, SLJIT_SIG_GREATER_EQUAL,
                                                 SLJIT_R0, 0, SLJIT_IMM, 0);
    sljit_emit_op2(c, SLJIT_ADD, SLJIT_R0, 0, SLJIT_R0, 0, SLJIT_IMM, (sljit_sw)d);
    sljit_emit_op2(c, SLJIT_SUB, SLJIT_R1, 0, SLJIT_R1, 0, SLJIT_IMM, 1);
    struct sljit_label* done = sljit_emit_label(c);
    if(floor_ok == NULL || done == NULL) {
        out->failed = true;
        return;
    }
    sljit_set_label(floor_ok, done);
    sljit_emit_op1(c, SLJIT_MOV, dst, 0, div ? SLJIT_R1 : SLJIT_R0, 0);
}

static bool emit_lir_int_binary(TinyJitEmitter* out, const JitLirFunction* lir,
                                const JitLirInst* inst, int pc) {
    struct sljit_compiler* c = out->compiler;
    const JitLirOperand* defs = jit_lir_inst_defs(lir, inst);
    const JitLirOperand* uses = jit_lir_inst_uses(lir, inst);
    if(inst->defs.count != 1 || inst->uses.count != 2) return false;
    const sljit_s32 dst = lir_phys_reg(defs[0]);
    sljit_s32 lhs, rhs;
    sljit_sw lhsw, rhsw;
    if(dst < 0 || !lir_source(lir, uses[0], &lhs, &lhsw) ||
       !lir_source(lir, uses[1], &rhs, &rhsw)) return false;
    switch(inst->op) {
        case JIT_LIR_ADD_I64:
        case JIT_LIR_SUB_I64:
        case JIT_LIR_MUL_I64: {
            const sljit_s32 op = inst->op == JIT_LIR_ADD_I64 ? SLJIT_ADD :
                                 inst->op == JIT_LIR_SUB_I64 ? SLJIT_SUB : SLJIT_MUL;
            /* The interpreter wraps on overflow; resume it to get its exact result. */
            sljit_emit_op2(c, op | SLJIT_SET_OVERFLOW, dst, 0, lhs, lhsw, rhs, rhsw);
            remember(out, sljit_emit_jump(c, SLJIT_OVERFLOW), pc, true);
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
                if((sljit_uw)rhsw >= 64u) emit_side_exit(out, pc);
            } else {
                remember(out, sljit_emit_cmp(c, SLJIT_GREATER_EQUAL, rhs, rhsw,
                                             SLJIT_IMM, 64), pc, true);
            }
            sljit_emit_op2(c, inst->op == JIT_LIR_SHL_I64 ? SLJIT_SHL : SLJIT_ASHR,
                           dst, 0, lhs, lhsw, rhs, rhsw);
            return true;
        case JIT_LIR_DIV_I64:
        case JIT_LIR_MOD_I64:
            if(rhs == SLJIT_IMM) {
                /* Only island_const_divisor() produces this operand: d >= 1. */
                if(rhsw >= 1) emit_divmod_const(out, inst->op, dst, lhs, lhsw, (int64_t)rhsw, pc);
                else emit_divmod(out, inst->op, dst, lhs, lhsw, rhs, rhsw, pc);
                return true;
            }
            emit_divmod(out, inst->op, dst, lhs, lhsw, rhs, rhsw, pc);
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

static bool emit_lir_island(TinyJitEmitter* out, const TinyJitIsland* island) {
    const JitLirFunction* lir = &island->lir;
    const JitLirBlock* block = c11__at(JitLirBlock, &lir->blocks, 0);
    struct sljit_compiler* c = out->compiler;
    int last_pc = island->first_pc - 1;
    c11__foreach(JitLirInst, &block->insts, inst) {
        if(inst->removed || inst->op == JIT_LIR_NOP) continue;
        const int pc = inst->source.bytecode_ip;
        if(pc < island->first_pc || pc >= island->last_pc || pc < last_pc)
            return false;
        if(pc != last_pc) {
            out->blocks[pc] = sljit_emit_label(c);
            if(out->blocks[pc] == NULL) return false;
            last_pc = pc;
        }
        const JitLirOperand* defs = jit_lir_inst_defs(lir, inst);
        const JitLirOperand* uses = jit_lir_inst_uses(lir, inst);
        if(inst->op == JIT_LIR_RETURN) continue;
        if(inst->op == JIT_LIR_INPUT) {
            if(inst->defs.count != 1 || inst->aux >= TINYJIT_MAX_REGS) return false;
            const sljit_s32 dst = lir_phys_reg(defs[0]);
            if(dst < 0) return false;
            /* R0/R1 are reserved emitters; they cannot hold colored values. */
            sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R0, 0,
                           SLJIT_MEM1(SLJIT_S0), field_offset(inst->aux, offsetof(py_TValue, type)));
            remember(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0,
                                         SLJIT_IMM, inst->aux2), pc, true);
            if(defs[0].as.preg.bank == JIT_PHYS_FPR_SCRATCH) {
                sljit_emit_fop1(c, inst->aux2 == tp_int ? SLJIT_CONV_F64_FROM_SW : SLJIT_MOV_F64,
                                dst, 0, SLJIT_MEM1(SLJIT_S0),
                                field_offset(inst->aux, offsetof(py_TValue, _f64)));
            } else {
                sljit_emit_op1(c, SLJIT_MOV, dst, 0, SLJIT_MEM1(SLJIT_S0),
                               field_offset(inst->aux, offsetof(py_TValue, _i64)));
            }
        } else if(inst->op == JIT_LIR_CONST_F64) {
            if(inst->defs.count != 1) return false;
            sljit_s32 dst = lir_phys_reg(defs[0]);
            if(dst < 0) return false;
            sljit_emit_fset64(c, dst, inst->imm.f64);
        } else if(inst->op == JIT_LIR_SPILL_LOAD) {
            if(inst->defs.count != 1 || inst->uses.count != 1) return false;
            sljit_s32 src;
            sljit_sw srcw;
            const sljit_s32 dst = lir_phys_reg(defs[0]);
            if(dst < 0 || !lir_source(lir, uses[0], &src, &srcw)) return false;
            if(defs[0].as.preg.bank == JIT_PHYS_FPR_SCRATCH)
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
            if(uses[1].kind == JIT_LIR_OPERAND_PREG && uses[1].as.preg.bank == JIT_PHYS_FPR_SCRATCH)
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
            RegOpcode cmp;
            switch(inst->aux) {
                case JIT_LIR_COND_EQ: cmp = RBC_CMP_EQ; break;
                case JIT_LIR_COND_NE: cmp = RBC_CMP_NE; break;
                case JIT_LIR_COND_LT: cmp = RBC_CMP_LT; break;
                case JIT_LIR_COND_LE: cmp = RBC_CMP_LE; break;
                case JIT_LIR_COND_GT: cmp = RBC_CMP_GT; break;
                case JIT_LIR_COND_GE: cmp = RBC_CMP_GE; break;
                default: return false;
            }
            sljit_s32 cond = floating ? float_compare_condition(cmp) : compare_condition(cmp);
            if(cond < 0) return false;
            struct sljit_jump* yes = floating ? sljit_emit_fcmp(c, cond, lhs, lhsw, rhs, rhsw)
                                              : sljit_emit_cmp(c, cond, lhs, lhsw, rhs, rhsw);
            sljit_emit_op1(c, SLJIT_MOV, dst, 0, SLJIT_IMM, 0);
            struct sljit_jump* done = sljit_emit_jump(c, SLJIT_JUMP);
            struct sljit_label* yes_label = sljit_emit_label(c);
            if(yes == NULL || done == NULL || yes_label == NULL) return false;
            sljit_set_label(yes, yes_label);
            sljit_emit_op1(c, SLJIT_MOV, dst, 0, SLJIT_IMM, 1);
            struct sljit_label* end_label = sljit_emit_label(c);
            if(end_label == NULL) return false;
            sljit_set_label(done, end_label);
        } else if(inst->op == JIT_LIR_SYNC_STATE) {
            if(inst->defs.count != 0 || inst->uses.count != 1 ||
               inst->aux >= TINYJIT_MAX_REGS || inst->aux2 > 3u) return false;
            emit_scalar_alias_clear(out, inst->aux);
            if(inst->aux2 == 3u) {
                emit_copy_value(c, inst->aux, (unsigned)inst->imm.i64);
                continue;
            }
            sljit_s32 src;
            sljit_sw srcw;
            if(!lir_source(lir, uses[0], &src, &srcw)) return false;
            if(inst->aux2 == 2u) {
                sljit_emit_op1(c, SLJIT_MOV, SLJIT_MEM1(SLJIT_S0), field_offset(inst->aux, 0),
                               SLJIT_IMM, scalar_header_word(tp_float));
                sljit_emit_fop1(c, SLJIT_MOV_F64, SLJIT_MEM1(SLJIT_S0),
                                field_offset(inst->aux, offsetof(py_TValue, _f64)), src, srcw);
            } else if(inst->aux2) {
                emit_store_bool(c, inst->aux, src, srcw);
            } else {
                emit_store_int(c, inst->aux, src, srcw);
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
                    remember(out, sljit_emit_fcmp(c, SLJIT_ORDERED_EQUAL,
                                                  rhs, rhsw, SLJIT_FR1, 0), pc, true);
                    break;
            }
            sljit_emit_fop2(c, operation, dst, 0, lhs, lhsw, rhs, rhsw);
        } else if(!emit_lir_int_binary(out, lir, inst, pc)) {
            return false;
        }
        if(out->failed || sljit_get_compiler_error(c) != SLJIT_SUCCESS) return false;
    }
    return true;
}

/* ------------------------------------------------------------------------ */
/* Control flow and non-island instructions                                  */
/* ------------------------------------------------------------------------ */

/* Bound native loops so GC, signals and profiling regain control regularly. */
static void emit_backedge_poll(TinyJitEmitter* out, int target) {
    struct sljit_compiler* c = out->compiler;
    sljit_emit_op2(c, SLJIT_SUB | SLJIT_SET_Z,
                   SLJIT_MEM1(SLJIT_S1), offsetof(TinyJitRun, fuel),
                   SLJIT_MEM1(SLJIT_S1), offsetof(TinyJitRun, fuel), SLJIT_IMM, 1);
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
    /* Like the interpreter, current += step wraps without a check. */
    sljit_emit_op2(c, SLJIT_ADD, SLJIT_MEM1(SLJIT_R0), current,
                   SLJIT_R1, 0, SLJIT_R2, 0);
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

#define IC_FIELD(field) ((sljit_sw)offsetof(RegInlineCache, field))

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

/* Copy RegVM register `src` to [dst + offset], via R0. */
static void emit_store_value(struct sljit_compiler* c, sljit_s32 dst, sljit_sw offset, unsigned src) {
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
                                 SLJIT_IMM, PK_OBJ_SHAPED_SLOTS), pc);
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
    sljit_emit_op2(c, SLJIT_MUL, SLJIT_R2, 0, SLJIT_R2, 0, SLJIT_IMM, (sljit_sw)sizeof(py_TValue));
    sljit_emit_op2(c, SLJIT_ADD, SLJIT_R2, 0, SLJIT_R2, 0, SLJIT_R1, 0);
}

/* LOAD_ATTR[_IC] A, Bx (in place): the REG_ATTR_CACHE_SHAPE_SLOT variant. */
static void emit_load_attr(TinyJitEmitter* out, RegBytecode inst, int pc) {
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
    struct sljit_compiler* c = out->compiler;
    const unsigned a = RBC_A(inst);
    emit_cache_entry(out, pc, REG_IC_KIND_STORE_ATTR);
    emit_shape_guard(out, pc, a + 1);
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
                                SLJIT_IMM, PK_OBJ_SHAPED_SLOTS), pc);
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
static sljit_sw SLJIT_FUNC tinyjit_helper_step(TinyJitRun* run, sljit_sw pc, RegJitStepFn step) {
    const bool ok = step(run->vm, run->frame, run->code, (int32_t)pc);
    run->caches = (RegInlineCache*)run->code->inline_caches.data;
    run->type_version = run->vm->type_version;
    run->helper_calls++;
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
    plan.version = pk_current_vm->type_version;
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
            case RBC_LOAD_GLOBAL: case RBC_LOAD_GLOBAL_IC:
            case RBC_LOAD_NONLOCAL: case RBC_LOAD_NONLOCAL_IC:
                if(RBC_BX(inst) >= decl->code.names.length) return NULL;
                /* Only the constructor binding may be read globally. */
                if(plan.global != NULL) return NULL;
                plan.global = c11__getitem(py_Name, &decl->code.names, RBC_BX(inst));
                values[a] = (Value){F_GLOBAL, 0};
                break;
            case RBC_LOAD_NIL: values[a] = (Value){F_NIL, 0}; break;
            case RBC_LOAD_ATTR: case RBC_LOAD_ATTR_IC: {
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
    py_Ref method = pk_tpfindmagic(pk_typeinfo(type), name);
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
    if(plan->version != pk_current_vm->type_version) return false;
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
    py_TypeInfo* ti = pk_typeinfo(plan->type);
    if(ti->magics_version != vm->type_version) pk_tpresolvemagics(ti);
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
            if(arg->type != field->type || !arg->is_ptr || arg->_obj->slots != PK_OBJ_SHAPED_SLOTS)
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
static PK_INLINE int native_call(VM* vm, py_Ref callable, int argc, py_Ref args) {
    /* py_call may receive C locals: let its normal path root them before a GC
     * safepoint. Declining here must neither allocate nor execute Python. */
    if(callable->type != tp_function || argc < 0 || vm->trace_info.func != NULL ||
       (vm->heap.gc_enabled && vm->heap.gc_counter >= vm->heap.gc_threshold)
#if PK_ENABLE_WATCHDOG
       || vm->watchdog_info.max_reset_time > 0
#endif
       ) return -1;
    Function* fn = py_touserdata(callable);
    FuncDecl* decl = fn->decl;
    RegCode* code = decl->regcode;
    if(fn->cfunc != NULL || decl->type != FuncType_SIMPLE ||
       decl->regcode_state != REGCODE_READY || code == NULL ||
       code->function_jit_state != REG_JIT_COMPILED || code->jit_code == NULL ||
       argc != decl->args.length ||
       ((TinyJitCode*)code->jit_code)->valid_entry_pc[0] == 0 ||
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

enum { INLINE_UNKNOWN, INLINE_ARGUMENT, INLINE_INTEGER, INLINE_RESULT };
typedef struct TinyInlineValue {
    int kind;
    int argument;
    py_i64 integer;
} TinyInlineValue;

/* R0/R1 load operands; the remaining scratch registers retain intermediate
 * results until all guards have passed. No Python-visible register is spilled. */
#define TINYJIT_INLINE_OPS (TINYJIT_LIR_GPRS - 2)
#define TINYJIT_INLINE_STEPS 32
enum { INLINE_ARITHMETIC, INLINE_BRANCH, INLINE_RETURN };
typedef struct TinyInlineOperation {
    TinyInlineValue lhs, rhs;
    sljit_s32 operation;
    unsigned kind, result, target;
} TinyInlineOperation;

typedef struct TinyInlinePlan {
    TinyInlineOperation operations[TINYJIT_INLINE_STEPS];
    bool integer_args[TINYJIT_MAX_REGS];
    unsigned count;
} TinyInlinePlan;

/* Expand forward paths independently, retaining symbolic values at joins.
 * Limits bound both code growth and analysis stack usage. No callee frame value
 * is written at runtime until a return; speculation may therefore restart the
 * original call without repeating Python effects. */
static bool inline_leaf_walk(FuncDecl* decl, TinyInlinePlan* plan, int pc,
                              TinyInlineValue* values, unsigned used, unsigned depth) {
    RegCode* rc = decl->regcode;
    for(; pc < rc->code.length; pc++) {
        if(plan->count == TINYJIT_INLINE_STEPS) return false;
        const RegBytecode inst = c11__getitem(RegBytecode, &rc->code, pc);
        const RegOpcode op = RBC_OP(inst);
        const unsigned a = RBC_A(inst), b = RBC_B(inst), d = RBC_C(inst);
        switch(op) {
            case RBC_NOP: break;
            case RBC_CHECK_BOUND: if(values[a].kind == INLINE_UNKNOWN) return false; break;
            case RBC_MOVE: values[a] = values[b]; break;
            case RBC_LOAD_I16: values[a] = (TinyInlineValue){INLINE_INTEGER, 0, RBC_SBX(inst)}; break;
            case RBC_LOAD_CONST: {
                if(RBC_BX(inst) >= decl->code.consts.length) return false;
                const py_TValue* value = c11__at(py_TValue, &decl->code.consts, RBC_BX(inst));
                if(value->type != tp_int) return false;
                values[a] = (TinyInlineValue){INLINE_INTEGER, 0, value->_i64};
                break;
            }
            case RBC_RETURN: {
                if(values[a].kind == INLINE_UNKNOWN) return false;
                TinyInlineOperation* step = &plan->operations[plan->count++];
                step->kind = INLINE_RETURN;
                step->lhs = values[a];
                return true;
            }
            case RBC_JUMP: {
                const int next = pc + RBC_SBX(inst);
                if(next <= pc || next >= rc->code.length) return false;
                pc = next - 1;
                break;
            }
            case RBC_CMP_BRANCH: case RBC_CMP_I8_BRANCH:
            case RBC_JUMP_IF_TRUE: case RBC_JUMP_IF_FALSE: {
                if(depth >= 4) return false;
                const unsigned at = plan->count++;
                TinyInlineOperation* step = &plan->operations[at];
                step->kind = INLINE_BRANCH;
                step->lhs = values[a];
                int next = pc + 1, target = pc + RBC_SBX(inst);
                if(op == RBC_JUMP_IF_TRUE || op == RBC_JUMP_IF_FALSE) {
                    step->rhs = (TinyInlineValue){INLINE_INTEGER, 0, 0};
                    step->operation = op == RBC_JUMP_IF_TRUE ? SLJIT_NOT_EQUAL : SLJIT_EQUAL;
                } else {
                    if(pc + 1 >= rc->code.length || (d & REG_CMP_BRANCH_CODE_MASK) >= 6) return false;
                    RegBytecode ext = c11__getitem(RegBytecode, &rc->code, pc + 1);
                    if(RBC_OP(ext) != RBC_SUPER_DATA) return false;
                    next = pc + 2 + RBC_A(ext);
                    target = pc + 1 + RBC_SBX(ext);
                    step->rhs = op == RBC_CMP_I8_BRANCH
                                    ? (TinyInlineValue){INLINE_INTEGER, 0, (int8_t)b} : values[b];
                    step->operation = compare_condition(compare_from_code(d));
                    if(!(d & REG_CMP_BRANCH_TRUE)) step->operation = invert_condition(step->operation);
                }
                if(next <= pc || target <= pc || next >= rc->code.length || target >= rc->code.length ||
                   step->lhs.kind == INLINE_UNKNOWN || step->rhs.kind == INLINE_UNKNOWN) return false;
                if(step->lhs.kind == INLINE_ARGUMENT) plan->integer_args[step->lhs.argument] = true;
                if(step->rhs.kind == INLINE_ARGUMENT) plan->integer_args[step->rhs.argument] = true;
                TinyInlineValue other[TINYJIT_MAX_REGS];
                memcpy(other, values, sizeof(other));
                if(!inline_leaf_walk(decl, plan, next, other, used, depth + 1)) return false;
                plan->operations[at].target = plan->count;
                return inline_leaf_walk(decl, plan, target, values, used, depth + 1);
            }
            default: {
                const JitLirOpcode arith = int_binary_lir(op);
                if(used == TINYJIT_INLINE_OPS || (arith != JIT_LIR_ADD_I64 &&
                   arith != JIT_LIR_SUB_I64 && arith != JIT_LIR_MUL_I64)) return false;
                TinyInlineOperation* operation = &plan->operations[plan->count];
                operation->lhs = values[b];
                operation->rhs = is_arith_i8(op) ? (TinyInlineValue){INLINE_INTEGER, 0, (int8_t)d} : values[d];
                if(operation->lhs.kind == INLINE_UNKNOWN || operation->rhs.kind == INLINE_UNKNOWN) return false;
                if(operation->lhs.kind == INLINE_ARGUMENT) plan->integer_args[operation->lhs.argument] = true;
                if(operation->rhs.kind == INLINE_ARGUMENT) plan->integer_args[operation->rhs.argument] = true;
                operation->operation = arith == JIT_LIR_ADD_I64 ? SLJIT_ADD
                                      : arith == JIT_LIR_SUB_I64 ? SLJIT_SUB : SLJIT_MUL;
                operation->kind = INLINE_ARITHMETIC;
                operation->result = used;
                values[a] = (TinyInlineValue){INLINE_RESULT, (int)used++, 0};
                plan->count++;
                break;
            }
        }
    }
    return false;
}

static bool inline_leaf_plan(FuncDecl* decl, TinyInlinePlan* plan) {
    RegCode* rc = RegVM__ensure_code(decl);
    if(rc == NULL || rc->code.length > 64 || rc->nregs > TINYJIT_MAX_REGS) return false;
    TinyInlineValue values[TINYJIT_MAX_REGS] = {0};
    for(int i = 0; i < decl->args.length; i++) values[i] = (TinyInlineValue){INLINE_ARGUMENT, i, 0};
    memset(plan, 0, sizeof(*plan));
    return inline_leaf_walk(decl, plan, 0, values, 0, 0);
}

/*
 * CALL[_IC] A, B, 0 whose call cache names a plain Python function with a
 * trivial body: when R[A] is still a function of that exact FuncDecl (retained
 * by the compiled code, so the identity cannot be recycled), with the cached
 * arity and no tracer, emit the constant or bounded pure leaf body. Anything else runs the
 * ordinary call helper. Returns false when the site does not qualify.
 */
static bool emit_trivial_call(TinyJitEmitter* out, RegBytecode inst, int pc) {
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
    if(decl->type != FuncType_SIMPLE) return false;
    bool bound;
    if(decl->args.length == (int)argc) bound = false;
    else if(decl->args.length == (int)argc + 1) bound = true;
    else return false;
    py_TValue result;
    const bool constant = trivial_callee_result(decl, &result);
    TinyInlinePlan plan;
    if(!constant && !inline_leaf_plan(decl, &plan)) return false;

    struct sljit_compiler* c = out->compiler;
    struct sljit_jump* fail[9 + 3 * TINYJIT_INLINE_STEPS];
    struct sljit_jump* done[TINYJIT_INLINE_STEPS];
    struct sljit_jump* branches[TINYJIT_INLINE_STEPS] = {0};
    struct sljit_label* labels[TINYJIT_INLINE_STEPS];
    unsigned ndone = 0;
    int fail_count = 5;
    const sljit_sw fn = (sljit_sw)offsetof(PyObject, flex);
    sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0),
                   field_offset(a, offsetof(py_TValue, type)));
    fail[0] = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, tp_function);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0),
                   field_offset(a, offsetof(py_TValue, _obj)));
    fail[1] = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_MEM1(SLJIT_R0),
                             fn + (sljit_sw)offsetof(Function, decl),
                             SLJIT_IMM, (sljit_sw)(uintptr_t)decl);
    fail[2] = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_MEM1(SLJIT_R0),
                             fn + (sljit_sw)offsetof(Function, cfunc), SLJIT_IMM, 0);
    sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0),
                   field_offset(a + 1, offsetof(py_TValue, type)));
    fail[3] = sljit_emit_cmp(c, bound ? SLJIT_EQUAL : SLJIT_NOT_EQUAL, SLJIT_R0, 0,
                             SLJIT_IMM, tp_nil);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S1), RUN_FIELD(vm));
    fail[4] = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_MEM1(SLJIT_R0),
                             (sljit_sw)offsetof(VM, trace_info.func), SLJIT_IMM, 0);
    if(!constant) {
        /* Preserve CALL's GC safepoint, including Python debug callbacks. */
        sljit_emit_op1(c, SLJIT_MOV_S32, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0), offsetof(VM, heap.gc_counter));
        sljit_emit_op1(c, SLJIT_MOV_S32, SLJIT_R2, 0, SLJIT_MEM1(SLJIT_R0), offsetof(VM, heap.gc_threshold));
        fail[fail_count++] = sljit_emit_cmp(c, SLJIT_SIG_GREATER_EQUAL, SLJIT_R1, 0, SLJIT_R2, 0);
        /* Inlining must still respect the call's recursion/value-stack limits. */
        sljit_emit_op1(c, SLJIT_MOV_S32, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0), offsetof(VM, recursion_depth));
        sljit_emit_op2(c, SLJIT_ADD, SLJIT_R1, 0, SLJIT_R1, 0, SLJIT_IMM, 1);
        sljit_emit_op1(c, SLJIT_MOV_S32, SLJIT_R2, 0, SLJIT_MEM1(SLJIT_R0), offsetof(VM, max_recursion_depth));
        fail[fail_count++] = sljit_emit_cmp(c, SLJIT_SIG_GREATER_EQUAL, SLJIT_R1, 0, SLJIT_R2, 0);
        sljit_emit_op2(c, SLJIT_ADD, SLJIT_R1, 0, SLJIT_S0, 0, SLJIT_IMM,
                       (code->nregs + (bound ? 1 : 2) + decl->regcode->nregs) * sizeof(py_TValue));
        fail[fail_count++] = sljit_emit_cmp(c, SLJIT_GREATER, SLJIT_R1, 0,
                                           SLJIT_MEM1(SLJIT_R0), offsetof(VM, stack.end));
#if PK_ENABLE_WATCHDOG
        fail[fail_count++] = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_MEM1(SLJIT_R0),
                                           offsetof(VM, watchdog_info.max_reset_time), SLJIT_IMM, 0);
#endif
        const unsigned base = a + (bound ? 1 : 2);
        /* Guards dominate every path, including sibling branches that reuse
         * scratch registers. Untouched arguments may still have any type. */
        for(int i = 0; i < decl->args.length; i++) {
            if(!plan.integer_args[i]) continue;
            sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0),
                           field_offset(base + i, offsetof(py_TValue, type)));
            fail[fail_count++] = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, tp_int);
        }
        for(unsigned j = 0; j < plan.count; j++) {
            const TinyInlineOperation* operation = &plan.operations[j];
            labels[j] = sljit_emit_label(c);
            if(labels[j] == NULL) { out->failed = true; return true; }
            if(operation->kind == INLINE_RETURN) {
                const TinyInlineValue value = operation->lhs;
                if(value.kind == INLINE_RESULT) emit_store_int(c, a, SLJIT_R(2 + value.argument), 0);
                else if(value.kind == INLINE_ARGUMENT) emit_copy_value(c, a, base + value.argument);
                else emit_store_int(c, a, SLJIT_IMM, value.integer);
                done[ndone++] = sljit_emit_jump(c, SLJIT_JUMP);
                continue;
            }
            const TinyInlineValue inputs[2] = {operation->lhs, operation->rhs};
            for(int i = 0; i < 2; i++) {
                if(inputs[i].kind == INLINE_ARGUMENT) {
                    const unsigned reg = base + inputs[i].argument;
                    emit_load_int(c, reg, SLJIT_R(i));
                } else if(inputs[i].kind == INLINE_RESULT) {
                    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R(i), 0, SLJIT_R(2 + inputs[i].argument), 0);
                } else {
                    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R(i), 0, SLJIT_IMM, inputs[i].integer);
                }
            }
            if(operation->kind == INLINE_BRANCH) {
                branches[j] = sljit_emit_cmp(c, operation->operation, SLJIT_R0, 0, SLJIT_R1, 0);
                if(branches[j] == NULL) { out->failed = true; return true; }
            } else {
                sljit_emit_op2(c, operation->operation | SLJIT_SET_OVERFLOW,
                               SLJIT_R(2 + operation->result), 0, SLJIT_R0, 0, SLJIT_R1, 0);
                fail[fail_count++] = sljit_emit_jump(c, SLJIT_OVERFLOW);
            }
        }
        for(unsigned j = 0; j < plan.count; j++)
            if(branches[j] != NULL) sljit_set_label(branches[j], labels[plan.operations[j].target]);
    } else {
        emit_template(c, a, &result);
        done[ndone++] = sljit_emit_jump(c, SLJIT_JUMP);
    }
    struct sljit_label* slow = sljit_emit_label(c);
    for(int i = 0; i < fail_count; i++) {
        if(fail[i] == NULL) {
            out->failed = true;
            return true;
        }
        sljit_set_label(fail[i], slow);
    }
    emit_helper_call(out, pc);
    struct sljit_label* after = sljit_emit_label(c);
    if(slow == NULL || after == NULL) {
        out->failed = true;
        return true;
    }
    for(unsigned i = 0; i < ndone; i++) {
        if(done[i] == NULL) { out->failed = true; return true; }
        sljit_set_label(done[i], after);
    }
    PK_INCREF(decl);
    target->inlined[target->inlined_count++] = decl;
    jit_trace(decl, "inlined at caller pc=%d (%u steps)", pc, constant ? 0u : plan.count);
    return true;
}

static sljit_sw SLJIT_FUNC tinyjit_iter_step(TinyJitRun* run, sljit_sw pc) {
    const int result = RegVM__jit_iter_next(run->vm, run->frame, run->code, (int32_t)pc);
    run->caches = (RegInlineCache*)run->code->inline_caches.data;
    run->type_version = run->vm->type_version;
    run->helper_calls++;
    return result;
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
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R2, 0, SLJIT_MEM1(SLJIT_R2), offsetof(List, data));
    } else {
        sljit_emit_op1(c, SLJIT_MOV_S32, SLJIT_R3, 0, SLJIT_MEM1(SLJIT_R0), ud + offsetof(tuple_iterator, length));
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R2, 0, SLJIT_MEM1(SLJIT_R0), ud + offsetof(tuple_iterator, p));
    }
    emit_conditionally_branch(out, SLJIT_SIG_GREATER_EQUAL, SLJIT_R1, 0, SLJIT_R3, 0,
                              pc, pc + RBC_SBX(inst));
    sljit_emit_op2(c, SLJIT_ADD32, SLJIT_MEM1(SLJIT_R0), index, SLJIT_R1, 0, SLJIT_IMM, 1);
    sljit_emit_op2(c, SLJIT_MUL, SLJIT_R1, 0, SLJIT_R1, 0, SLJIT_IMM, sizeof(py_TValue));
    sljit_emit_op2(c, SLJIT_ADD, SLJIT_R2, 0, SLJIT_R2, 0, SLJIT_R1, 0);
    emit_load_value(c, a + 1, SLJIT_R2, 0);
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

static sljit_sw SLJIT_FUNC tinyjit_iter_unpack_step(TinyJitRun* run, sljit_sw pc) {
    const int result = RegVM__jit_iter_next_unpack2(run->vm, run->frame, run->code, (int32_t)pc);
    run->caches = (RegInlineCache*)run->code->inline_caches.data;
    run->type_version = run->vm->type_version;
    run->helper_calls++;
    return result;
}

/* FOR_* A then UNPACK_SEQUENCE dst, A + 1, 2 in the same block: one fused helper. */
static bool can_fuse_iter_unpack(const TinyJitEmitter* out, RegBytecode inst, int pc) {
    const RegCode* code = out->code;
    if(pc + 1 >= code->code.length || out->entry == NULL || out->entry[pc + 1] ||
       out->kind[pc + 1] != TINYJIT_SITE_HELPER)
        return false;
    const RegBytecode next = c11__getitem(RegBytecode, &code->code, pc + 1);
    return RBC_OP(next) == RBC_UNPACK_SEQUENCE && RBC_B(next) == RBC_A(inst) + 1u &&
           RBC_C(next) == 2 && RBC_A(next) + 1u < code->nregs;
}

static void emit_iter_unpack_helper(TinyJitEmitter* out, RegBytecode inst, int pc) {
    struct sljit_compiler* c = out->compiler;
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_S1, 0);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_IMM, (sljit_sw)pc);
    sljit_emit_icall(c, SLJIT_CALL, SLJIT_ARGS2(W, P, W), SLJIT_IMM,
                     SLJIT_FUNC_ADDR(tinyjit_iter_unpack_step));
    remember_target(out, sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, 0),
                    pc, TINYJIT_TARGET_ERROR);
    emit_conditionally_branch(out, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, 2,
                              pc, pc + RBC_SBX(inst));
}

static void release_inlined(TinyJitCode* code) {
    uint32_t count = code->inlined_count;
    code->inlined_count = 0;
    for(uint32_t i = 0; i < count; i++) PK_DECREF(code->inlined[i]);
}

/*
 * helper(run, pc, step); a false result leaves through the error exit of `pc`.
 * Only S0/S1/S2 survive the call, which is all native code keeps outside islands.
 */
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
    py_ItemRef int_method = pk_tpfindmagic(pk_typeinfo(tp_int), __neg__);
    py_ItemRef float_method = pk_tpfindmagic(pk_typeinfo(tp_float), __neg__);
    const bool native_int = int_method != NULL && int_method->type == tp_nativefunc &&
                            int_method->_cfunc == pk_int__neg__;
    const bool native_float = float_method != NULL && float_method->type == tp_nativefunc &&
                              float_method->_cfunc == pk_float__neg__;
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
                                       (sljit_sw)pk_current_vm->type_version);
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
static void emit_unpack(TinyJitEmitter* out, RegBytecode inst, int pc) {
    struct sljit_compiler* c = out->compiler;
    sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0),
                   field_offset(RBC_B(inst), offsetof(py_TValue, type)));
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R2, 0, SLJIT_MEM1(SLJIT_S0),
                   field_offset(RBC_B(inst), offsetof(py_TValue, _obj)));
    struct sljit_jump* tuple = sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, tp_tuple);
    ic_miss(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, tp_list), pc);
    sljit_emit_op1(c, SLJIT_MOV_S32, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_R2),
                   offsetof(PyObject, flex) + offsetof(List, length));
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R2, 0, SLJIT_MEM1(SLJIT_R2),
                   offsetof(PyObject, flex) + offsetof(List, data));
    struct sljit_jump* ready = sljit_emit_jump(c, SLJIT_JUMP);
    bind_local(out, tuple, sljit_emit_label(c));
    sljit_emit_op1(c, SLJIT_MOV_S32, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_R2), offsetof(PyObject, slots));
    sljit_emit_op2(c, SLJIT_ADD, SLJIT_R2, 0, SLJIT_R2, 0, SLJIT_IMM, offsetof(PyObject, flex));
    bind_local(out, ready, sljit_emit_label(c));
    ic_miss(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, RBC_C(inst)), pc);
    for(unsigned i = 0; i < RBC_C(inst); i++)
        emit_load_value(c, RBC_A(inst) + i, SLJIT_R2, i * sizeof(py_TValue));
}

/* The opcode deliberately bypasses list.append method lookup, just as RegVM
 * does. Only buffer growth needs a helper; no GC allocation occurs here. */
static void emit_list_append(TinyJitEmitter* out, RegBytecode inst, int pc) {
    struct sljit_compiler* c = out->compiler;
    sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0),
                   field_offset(RBC_A(inst), offsetof(py_TValue, type)));
    ic_miss(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, tp_list), pc);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R3, 0, SLJIT_MEM1(SLJIT_S0),
                   field_offset(RBC_A(inst), offsetof(py_TValue, _obj)));
    const sljit_sw base = offsetof(PyObject, flex);
    sljit_emit_op1(c, SLJIT_MOV_S32, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R3), base + offsetof(List, length));
    sljit_emit_op1(c, SLJIT_MOV_S32, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_R3), base + offsetof(List, capacity));
    ic_miss(out, sljit_emit_cmp(c, SLJIT_GREATER_EQUAL, SLJIT_R1, 0, SLJIT_R0, 0), pc);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R2, 0, SLJIT_MEM1(SLJIT_R3), base + offsetof(List, data));
    sljit_emit_op2(c, SLJIT_MUL, SLJIT_R0, 0, SLJIT_R1, 0, SLJIT_IMM, sizeof(py_TValue));
    sljit_emit_op2(c, SLJIT_ADD, SLJIT_R2, 0, SLJIT_R2, 0, SLJIT_R0, 0);
    emit_store_value(c, SLJIT_R2, 0, RBC_B(inst));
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

static double SLJIT_FUNC tinyjit_float_mod(double a, double b) {
    double q, r;
    cpy312__float_divmod(a, b, &q, &r);
    return r;
}

static void emit_float_divmod(TinyJitEmitter* out, RegBytecode inst, int pc) {
    struct sljit_compiler* c = out->compiler;
    const bool modulo = RBC_OP(inst) == RBC_MOD;
    if(!pk_number_divmod_native(modulo)) {
        remember_target(out, sljit_emit_jump(c, SLJIT_JUMP), pc, TINYJIT_TARGET_SLOW);
        return;
    }
    py_Type types[2];
    if(!profile_float_inputs(out->code, pc, RBC_OP(inst), types)) { out->failed = true; return; }
    ic_miss(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_MEM1(SLJIT_S1), RUN_FIELD(type_version),
                               SLJIT_IMM, (sljit_sw)pk_current_vm->type_version), pc);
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
    py_ItemRef method = pk_tpfindmagic(pk_typeinfo(tp_list), store ? __setitem__ : __getitem__);
    if(method == NULL || method->type != tp_nativefunc ||
       method->_cfunc != (store ? pk_list__setitem__ : pk_list__getitem__)) {
        remember_target(out, sljit_emit_jump(c, SLJIT_JUMP), pc, TINYJIT_TARGET_SLOW);
        return;
    }
    ic_miss(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_MEM1(SLJIT_S1),
                               RUN_FIELD(type_version), SLJIT_IMM,
                               (sljit_sw)pk_current_vm->type_version), pc);
    sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0),
                   field_offset(b, offsetof(py_TValue, type)));
    ic_miss(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, tp_list), pc);
    sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0),
                   field_offset(index, offsetof(py_TValue, type)));
    ic_miss(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, tp_int), pc);
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0),
                   field_offset(b, offsetof(py_TValue, _obj)));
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
    sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_R0),
                   offsetof(PyObject, flex) + offsetof(List, data));
    sljit_emit_op2(c, SLJIT_MUL, SLJIT_R1, 0, SLJIT_R1, 0, SLJIT_IMM, sizeof(py_TValue));
    sljit_emit_op2(c, SLJIT_ADD, SLJIT_R0, 0, SLJIT_R0, 0, SLJIT_R1, 0);
    for(size_t i = 0; i < sizeof(py_TValue); i += sizeof(uint64_t)) {
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0,
                       store ? SLJIT_MEM1(SLJIT_S0) : SLJIT_MEM1(SLJIT_R0),
                       store ? field_offset(a, i) : (sljit_sw)i);
        sljit_emit_op1(c, SLJIT_MOV,
                       store ? SLJIT_MEM1(SLJIT_R0) : SLJIT_MEM1(SLJIT_S0),
                       store ? (sljit_sw)i : field_offset(a, i), SLJIT_R1, 0);
    }
}

/* This helper cannot allocate, raise or call Python. A failed primitive probe
 * has no effects, so the caller may execute the original opcode exactly once. */
static sljit_sw SLJIT_FUNC tinyjit_dict_lookup(TinyJitRun* run, sljit_sw word) {
    const RegBytecode inst = (RegBytecode)word;
    py_TValue* R = run->frame->locals;
    DictEntry* entry;
    if(!pk_dict_lookup_primitive(&R[RBC_B(inst)], &R[RBC_C(inst)], &entry)) return 0;
    if(RBC_OP(inst) == RBC_LOAD_SUBSCR) {
        if(entry == NULL) return 0; /* Preserve __missing__ and KeyError. */
        R[RBC_A(inst)] = entry->val;
    } else {
        py_newbool(&R[RBC_A(inst)], (entry != NULL) != (RBC_OP(inst) == RBC_NOT_CONTAINS));
    }
    return 1;
}

static void emit_dict_lookup(TinyJitEmitter* out, RegBytecode inst, int pc) {
    struct sljit_compiler* c = out->compiler;
    const bool load = RBC_OP(inst) == RBC_LOAD_SUBSCR;
    py_ItemRef method = pk_tpfindmagic(pk_typeinfo(tp_dict), load ? __getitem__ : __contains__);
    if(method == NULL || method->type != tp_nativefunc ||
       method->_cfunc != (load ? pk_dict__getitem__ : pk_dict__contains__)) {
        emit_helper_call(out, pc);
        return;
    }
    struct sljit_jump* fail[3];
    sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0),
                   field_offset(RBC_B(inst), offsetof(py_TValue, type)));
    fail[0] = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, tp_dict);
    fail[1] = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_MEM1(SLJIT_S1), RUN_FIELD(type_version),
                             SLJIT_IMM, (sljit_sw)pk_current_vm->type_version);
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
    py_ItemRef method = pk_tpfindmagic(pk_typeinfo(tp_tuple), __getitem__);
    if(method == NULL || method->type != tp_nativefunc || method->_cfunc != pk_tuple__getitem__) {
        emit_dict_lookup(out, inst, pc);
        return;
    }
    struct sljit_jump* fail[4];
    sljit_emit_op1(c, SLJIT_MOV_S16, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S0),
                   field_offset(RBC_B(inst), offsetof(py_TValue, type)));
    fail[0] = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, tp_tuple);
    fail[1] = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_MEM1(SLJIT_S1), RUN_FIELD(type_version),
                             SLJIT_IMM, (sljit_sw)pk_current_vm->type_version);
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
    sljit_emit_op2(c, SLJIT_MUL, SLJIT_R1, 0, SLJIT_R1, 0, SLJIT_IMM, sizeof(py_TValue));
    sljit_emit_op2(c, SLJIT_ADD, SLJIT_R2, 0, SLJIT_R0, 0, SLJIT_R1, 0);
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
        case JIT_EA_LIST:
            py_newlistn(&R[first], v->slot_count);
            for(int i = 0; i < v->slot_count; i++) py_list_setitem(&R[first], i, &save[i]);
            break;
        case JIT_EA_OBJECT:
            /*
             * The fields as the program left them, written in __init__'s store
             * order: re-running __init__ (or setattr) would observe class
             * changes made since the allocation.
             */
            py_newobject(&R[first], v->type, PK_OBJ_SHAPED_SLOTS, 0);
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
#if PK_ENABLE_WATCHDOG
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
        sljit_emit_op1(c, SLJIT_MOV_S32, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0), offsetof(VM, heap.gc_counter));
        sljit_emit_op1(c, SLJIT_MOV_S32, SLJIT_R2, 0, SLJIT_MEM1(SLJIT_R0), offsetof(VM, heap.gc_threshold));
        remember(out, sljit_emit_cmp(c, SLJIT_SIG_GREATER_EQUAL, SLJIT_R1, 0, SLJIT_R2, 0), pc, true);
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
#if PK_ENABLE_WATCHDOG
        remember(out, sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_MEM1(SLJIT_R0),
                                    offsetof(VM, watchdog_info.max_reset_time), SLJIT_IMM, 0), pc, true);
#endif
        const py_TypeInfo* ti = pk_typeinfo(v->type);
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
                (sljit_sw)pk_current_vm->type_version);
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
    if(RBC_OP(inst) == RBC_LOAD_SUBSCR) emit_tuple_load(out, inst, pc);
    else emit_helper_call(out, pc);
    struct sljit_label* after = sljit_emit_label(c);
    if(done == NULL || out->slow[pc] == NULL || after == NULL) {
        out->failed = true;
        return;
    }
    sljit_set_label(done, after);
}

static bool emit_instructions(TinyJitEmitter* out,
                              const RegCode* code, const CodeObject* source,
                              const TinyJitIsland* islands, int island_count) {
    struct sljit_compiler* c = out->compiler;
    int island_index = 0;
    for(int pc = 0; pc < code->code.length; pc++) {
        if(island_index < island_count && islands[island_index].first_pc == pc) {
            const TinyJitIsland* island = &islands[island_index];
            if(!emit_lir_island(out, island)) return false;
            pc = island->last_pc - 1;
            island_index++;
            continue;
        }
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
            if(is_iter_helper_op(op) && can_fuse_iter_unpack(out, inst, pc)) {
                emit_iter_unpack_helper(out, inst, pc);
                /* The unpack at pc + 1 is done: keep its block label and alias bookkeeping. */
                out->blocks[pc + 1] = sljit_emit_label(c);
                if(out->blocks[pc + 1] == NULL) return false;
                emit_alias_clears(out, pc + 1, pc + 2);
                if(out->failed || sljit_get_compiler_error(c) != SLJIT_SUCCESS) return false;
                pc++;
                continue;
            }
            if(op == RBC_FOR_LIST || op == RBC_FOR_TUPLE) emit_sequence_iteration(out, inst, pc);
            else if(is_iter_helper_op(op)) emit_iter_helper(out, inst, pc);
            else if(op == RBC_CONTAINS || op == RBC_NOT_CONTAINS) emit_dict_lookup(out, inst, pc);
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
            case RBC_LOAD_SUBSCR: case RBC_STORE_SUBSCR:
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
            case RBC_LOAD_GLOBAL: case RBC_LOAD_GLOBAL_IC:
                if(!emit_global_update(out, source, inst, pc)) emit_load_global(out, source, inst, pc);
                emit_slow_path(out, pc);
                break;
            case RBC_LOAD_NONLOCAL: case RBC_LOAD_NONLOCAL_IC:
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
            case RBC_LOAD_ATTR: case RBC_LOAD_ATTR_IC:
                emit_load_attr(out, inst, pc);
                emit_slow_path(out, pc);
                break;
            case RBC_STORE_ATTR: case RBC_STORE_ATTR_IC:
                emit_store_attr(out, inst, pc);
                emit_slow_path(out, pc);
                break;
            case RBC_LOAD_METHOD: case RBC_LOAD_METHOD_IC:
                emit_load_method(out, inst, pc);
                emit_slow_path(out, pc);
                break;
            case RBC_RETURN: sljit_emit_return(c, SLJIT_MOV, SLJIT_IMM, (sljit_sw)a); break;
            case RBC_RETURN_NONE:
                sljit_emit_return(c, SLJIT_MOV, SLJIT_IMM, TINYJIT_RETURN_NONE); break;
            default:
                /* No native implementation: let the interpreter execute it. */
                emit_side_exit(out, pc);
                break;
        }
        if(out->failed || sljit_get_compiler_error(c) != SLJIT_SUCCESS) return false;
    }
    sljit_emit_return(c, SLJIT_MOV, SLJIT_IMM,
                      TINYJIT_RESUME_BASE + code->code.length - 1);
    for(int pc = 0; pc < code->code.length; pc++) {
        out->resume[pc] = sljit_emit_label(c);
        if(out->resume[pc] == NULL) return false;
        /* Some object may exist here: the interpreter needs it for real. */
        if(out->materialize[pc]) emit_materialize_call(c);
        sljit_emit_return(c, SLJIT_MOV, SLJIT_IMM, TINYJIT_RESUME_BASE + pc);
    }
    for(int pc = 0; pc < code->code.length; pc++) {
        if(!site_calls_helper(code, out->kind, pc)) continue;
        out->error[pc] = sljit_emit_label(c);
        if(out->error[pc] == NULL) return false;
        sljit_emit_return(c, SLJIT_MOV, SLJIT_IMM, TINYJIT_ERROR_BASE + pc);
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
}

static TinyJitCode* compile_function(const FuncDecl* decl, const RegCode* code) {
    if(code->nregs == 0 || code->nregs > TINYJIT_MAX_REGS ||
       code->code.length < 2 || code->code.length > TINYJIT_MAX_CODE ||
       code->source_ip.length != code->code.length ||
       code->runtime_sites.length != code->code.length) {
        jit_trace(decl, "rejected: shape (nregs=%d, length=%d)", code->nregs, code->code.length);
        return NULL;
    }
    uint8_t* kind = calloc((size_t)code->code.length, sizeof(uint8_t));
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
                  kind[pc] == TINYJIT_SITE_FLOAT_ISLAND || kind[pc] == TINYJIT_SITE_HELPER) {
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
        } else if((op == RBC_LOAD_METHOD || op == RBC_LOAD_METHOD_IC) &&
                  (RBC_A(word) + 1u >= code->nregs || RBC_BX(word) >= decl->code.names.length)) {
            problem = "LOAD_METHOD operand out of range";
        } else if((op == RBC_CALL || op == RBC_CALL_IC) &&
                  RBC_A(word) + 2u + RBC_B(word) + 2u * RBC_C(word) > (unsigned)code->nregs) {
            problem = "CALL window out of range";
        } else if((op == RBC_STORE_ATTR || op == RBC_STORE_ATTR_IC) &&
                  RBC_A(word) + 1u >= code->nregs) {
            problem = "STORE_ATTR object register out of range";
        } else if((op == RBC_LOAD_GLOBAL || op == RBC_LOAD_GLOBAL_IC ||
                   op == RBC_LOAD_NONLOCAL || op == RBC_LOAD_NONLOCAL_IC ||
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
            free(kind);
            return NULL;
        }
    }
    /* Escape analysis: allocations whose objects never escape are removed. */
    JitEaResult ea;
    JitEa__analyze(code, &decl->code, &ea, factory_accepts_virtual);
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
    for(int i = 0; i < ea.virtual_count; i++) {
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
        free(kind);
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
    bool* entry = calloc((size_t)code->code.length, sizeof(bool));
    if(entry == NULL || !native_entry_points(code, entry)) {
        jit_trace(decl, "rejected: invalid control flow");
        goto failure;
    }
    if(!prepare_lir_islands(code, entry, kind, &islands, &island_count, &max_stack_bytes,
                            &colored_vregs, &spilled_vregs, &lir_instructions)) {
        jit_trace(decl, "rejected: LIR island preparation failed");
        islands = NULL;
        island_count = 0;
        goto failure;
    }
    if(max_stack_bytes > SLJIT_MAX_LOCAL_SIZE) {
        jit_trace(decl, "rejected: native frame too large (%u bytes)", max_stack_bytes);
        goto failure;
    }

    /* Allocated first: native code addresses result->validated[] directly. */
    result = calloc(1, sizeof(*result));
    out.code = code;
    out.kind = kind;
    out.ea = &ea;
    out.target = result;
    out.entry = entry;
    out.code_length = code->code.length;
    out.fix_capacity = (size_t)out.code_length * 16u;
    out.blocks = calloc((size_t)out.code_length, sizeof(*out.blocks));
    out.resume = calloc((size_t)out.code_length, sizeof(*out.resume));
    out.error = calloc((size_t)out.code_length, sizeof(*out.error));
    out.slow = calloc((size_t)out.code_length, sizeof(*out.slow));
    out.materialize = calloc((size_t)out.code_length, sizeof(*out.materialize));
    out.fixes = calloc(out.fix_capacity, sizeof(*out.fixes));
    out.compiler = sljit_create_compiler(NULL);
    if(result == NULL || out.blocks == NULL || out.resume == NULL || out.error == NULL ||
       out.slow == NULL || out.materialize == NULL ||
       out.fixes == NULL || out.compiler == NULL) goto failure;
    for(int pc = 0; ea.live != NULL && pc < out.code_length; pc++) out.materialize[pc] = ea.live[pc];
    for(int i = 0; i < ea.virtual_count; i++) {
        result->validated[i] = pk_current_vm->type_version; /* checked by the analysis */
    }

    /*
     * Integer arguments without the _R suffix are delivered by SLJIT directly in
     * saved registers: S0 = RegVM registers, S1 = TinyJitRun*, S2 = entry PC.
     */
    sljit_emit_enter(out.compiler, 0, SLJIT_ARGS3(W, P, P, W),
                     TINYJIT_LIR_GPRS | SLJIT_ENTER_FLOAT(TINYJIT_LIR_FPRS),
                     3, (sljit_s32)max_stack_bytes);
    if(sljit_get_compiler_error(out.compiler) != SLJIT_SUCCESS) goto failure;
    /* Function entry uses PC 0; loop JIT requests enter at a hot loop header. */
    for(int pc = 0; pc < code->code.length; pc++) {
        if(!entry[pc]) continue;
        if(!remember(&out, sljit_emit_cmp(out.compiler, SLJIT_EQUAL,
                    SLJIT_S2, 0, SLJIT_IMM, pc), pc, false)) goto failure;
    }
    /* Never guess a PC: an unknown entry leaves the interpreter state untouched. */
    sljit_emit_return(out.compiler, SLJIT_MOV, SLJIT_IMM, TINYJIT_NOT_ENTERED);
    if(sljit_get_compiler_error(out.compiler) != SLJIT_SUCCESS) goto failure;
    if(!emit_instructions(&out, code, &decl->code, islands, island_count)) goto failure;

    void* executable = sljit_generate_code(out.compiler, 0, NULL);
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
    result->virtual_sites = virtual_sites;
    _Static_assert(sizeof(TinyJitEntry) == sizeof(void*), "Incompatible native code pointer");
    memcpy(&result->entry, &executable, sizeof(result->entry));
    result->scalar = JitScalar__compile(decl, code);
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
    free(entry);
    free(kind);
    free(out.blocks);
    free(out.resume);
    free(out.error);
    free(out.slow);
    free(out.materialize);
    free(out.fixes);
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
    if(result != NULL) release_inlined(result);
    free(result);
    free(entry);
    free(kind);
    free(out.blocks);
    free(out.resume);
    free(out.error);
    free(out.slow);
    free(out.materialize);
    free(out.fixes);
    free_lir_islands(islands, island_count);
    return NULL;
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
    free(code);
}

static uint64_t hash_bytes(uint64_t hash, const void* data, size_t length) {
    const unsigned char* bytes = data;
    for(size_t i = 0; i < length; i++) {
        hash ^= bytes[i];
        hash *= UINT64_C(1099511628211);
    }
    return hash;
}

static uint64_t code_signature(const FuncDecl* decl, const RegCode* code) {
    uint64_t hash = UINT64_C(14695981039346656037);
    hash = hash_bytes(hash, &code->nregs, sizeof(code->nregs));
    hash = hash_bytes(hash, &code->code.length, sizeof(code->code.length));
    hash = hash_bytes(hash, code->code.data,
                      (size_t)code->code.length * sizeof(RegBytecode));
    hash = hash_bytes(hash, &decl->code.consts.length,
                      sizeof(decl->code.consts.length));
    hash = hash_bytes(hash, decl->code.consts.data,
                      (size_t)decl->code.consts.length * sizeof(py_TValue));
    return hash;
}

static bool native_compile(VM* vm, const RegJitCompileRequest* request, void* userdata) {
    (void)vm;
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
    TinyJitCode* compiled = compile_function(request->decl, request->code);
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

static bool native_enter_at(VM* vm, py_Frame* frame, RegCode* code,
                            int32_t start_pc, RegJitExit* exit, void* userdata) {
    TinyJitContext* context = userdata;
    if(context == NULL || frame == NULL || code == NULL || exit == NULL ||
       frame->locals == NULL || code->nregs == 0 || code->nregs > TINYJIT_MAX_REGS ||
       start_pc < 0 || start_pc >= code->code.length) return false;
    TinyJitCode* compiled = find_code(context, code, frame->co);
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
#if PK_ENABLE_WATCHDOG
       || vm->watchdog_info.max_reset_time > 0
#endif
       ) return false;
    py_TypeInfo* ti = pk_typeinfo(type);
    if(ti->magics_version != vm->type_version) pk_tpresolvemagics(ti);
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
        ShapeArena* arena = pk_type_shape_arena(type);
        Shape* shape = ShapeArena__root(arena);
        for(int i = 0; i < plan->field_count; i++)
            shape = ShapeArena__transition(arena, shape, plan->fields[i].name);
        code->constructor_shape = shape;
        code->constructor_version = vm->type_version;
    }
    py_newobject(&vm->last_retval, type, PK_OBJ_SHAPED_SLOTS, 0);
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
                "helper_errors=%llu side_exit_sites=%llu released=%llu "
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
                (unsigned long long)context->virtual_sites,
                (unsigned long long)context->materialized,
                (unsigned long long)context->virtual_factory_returns);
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
