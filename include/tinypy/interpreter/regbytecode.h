#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#include "tinypy/common/vector.h"
#include "tinypy/objects/codeobject.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * 32-bit register bytecode.
 *
 * ABC:   [ C:8 | B:8 | A:8 | OP:8 ]
 * ABx:   [       Bx:16 | A:8 | OP:8 ]
 * AsBx:  [      sBx:16 | A:8 | OP:8 ]
 * Ax:    [             Ax:24 | OP:8 ]
 *
 * Registers 0..co->nlocals-1 are function locals. Remaining registers are
 * canonical operand-stack slots and block-local temporaries produced by the
 * stack-to-register lowering pass.
 */
typedef uint32_t RegBytecode;
/* True only in unchecked RegVM dispatch. Never emitted for native code. */
#define RBC_BOOL_VIRTUAL_GUARD 2u
/* LOAD_BOOL A, 3, C: R[A] = R[C - 1] is an int or a float (versioned range
 * loops: hir_version.h). */
#define RBC_BOOL_NUMERIC_GUARD 3u
/* B = RBC_BOOL_TUPLE_GUARD + n - 1 (n <= 8): R[A] = R[C-1] is an exact tuple of n
 * items (a tuple local guard, hir_version.h). */
#define RBC_BOOL_TUPLE_GUARD 4u

typedef enum RegOpcode {
    RBC_NOP = 0,
    RBC_MOVE,
    RBC_CHECK_BOUND,

    RBC_LOAD_CONST,
    RBC_LOAD_NONE,
    RBC_LOAD_NIL,
    RBC_LOAD_ELLIPSIS,
    RBC_LOAD_BOOL, /* A = dst, B = bool or virtual guard, C = 0 or trace fallback local + 1 */
    RBC_LOAD_I16,
    RBC_LOAD_NAME_INT,

    RBC_LOAD_GLOBAL,
    RBC_LOAD_NONLOCAL,
    RBC_LOAD_FUNCTION,
    RBC_LOAD_ATTR,
    RBC_LOAD_METHOD,
    RBC_LOAD_SUBSCR,

    RBC_STORE_GLOBAL,
    RBC_STORE_ATTR,
    RBC_STORE_SUBSCR,
    RBC_DELETE_FAST,
    RBC_DELETE_GLOBAL,
    RBC_DELETE_ATTR,
    RBC_DELETE_SUBSCR,

    RBC_BUILD_IMAG,
    RBC_BUILD_BYTES,
    RBC_BUILD_TUPLE,
    RBC_BUILD_LIST,
    RBC_BUILD_DICT,
    RBC_BUILD_SLICE,
    RBC_BUILD_STRING,

    RBC_ADD,
    RBC_SUB,
    RBC_MUL,
    RBC_TRUEDIV,
    RBC_FLOORDIV,
    RBC_MOD,
    RBC_POW,
    RBC_LSHIFT,
    RBC_RSHIFT,
    RBC_BITAND,
    RBC_BITOR,
    RBC_BITXOR,
    RBC_MATMUL,

    RBC_CMP_LT,
    RBC_CMP_LE,
    RBC_CMP_EQ,
    RBC_CMP_NE,
    RBC_CMP_GT,
    RBC_CMP_GE,
    RBC_IS,
    RBC_IS_NOT,
    RBC_CONTAINS,
    RBC_NOT_CONTAINS,

    RBC_NEG,
    RBC_NOT,
    RBC_INVERT,

    RBC_GET_ITER,
    RBC_FOR_ITER,

    RBC_JUMP,
    RBC_JUMP_IF_FALSE,
    RBC_JUMP_IF_TRUE,
    RBC_JUMP_IF_TRUE_OR_POP,
    RBC_JUMP_IF_FALSE_OR_POP,
    RBC_SHORTCUT_IF_FALSE_OR_POP,
    RBC_JUMP_IF_NOT_MATCH,

    RBC_CALL,

    RBC_LIST_APPEND,
    RBC_DICT_ADD,

    RBC_UNPACK_SEQUENCE,
    RBC_UNPACK_EX, /* R[A] -> R[A..A+C+B]: C prefix, list remainder, B suffix */
    RBC_MATCH_PATTERN, /* R[A] = match(R[B], recipe R[C]); captures or None */
    RBC_FORMAT_STRING,

    RBC_RETURN,
    RBC_RETURN_NONE,

    /* Adaptive arithmetic specializations. Operand layout matches the generic op. */
    RBC_ADD_INT,
    RBC_SUB_INT,
    RBC_MUL_INT,
    RBC_ADD_NUM,
    RBC_SUB_NUM,
    RBC_MUL_NUM,

    RBC_CMP_LT_INT,
    RBC_CMP_LE_INT,
    RBC_CMP_EQ_INT,
    RBC_CMP_NE_INT,
    RBC_CMP_GT_INT,
    RBC_CMP_GE_INT,

    RBC_CMP_LT_NUM,
    RBC_CMP_LE_NUM,
    RBC_CMP_EQ_NUM,
    RBC_CMP_NE_NUM,
    RBC_CMP_GT_NUM,
    RBC_CMP_GE_NUM,

    /* Inline-cache specializations. */
    RBC_LOAD_GLOBAL_IC,
    RBC_LOAD_ATTR_IC,
    RBC_LOAD_METHOD_IC,
    RBC_CALL_IC,
    RBC_STORE_ATTR_IC,
    /* LOAD_NONLOCAL in a function without closure == global/builtin lookup. */
    RBC_LOAD_NONLOCAL_IC,

    /* Iterator specializations. */
    RBC_FOR_GENERATOR,
    RBC_FOR_ARRAY2D,
    RBC_FOR_LIST,
    RBC_FOR_TUPLE,
    RBC_FOR_DICT,
    RBC_FOR_RANGE,
    RBC_FOR_STR,

    /* Static superinstructions emitted after lowering. */
    RBC_ADD_I8,
    RBC_SUB_I8,
    RBC_MUL_I8,
    RBC_CMP_LT_I8,
    RBC_CMP_LE_I8,
    RBC_CMP_EQ_I8,
    RBC_CMP_NE_I8,
    RBC_CMP_GT_I8,
    RBC_CMP_GE_I8,
    RBC_CMP_BRANCH,
    RBC_CMP_I8_BRANCH,
    RBC_SUPER_DATA,
    RBC_FOR_DICT_UNPACK,
    RBC_LOAD_SUBSCR_OP,
    RBC_LOAD_ATTR_OP_IC,
    RBC_LOAD_METHOD_CALL_IC,
    RBC_LOAD_GLOBAL_CALL_IC,
    RBC_LOAD_NONLOCAL_CALL_IC,
    RBC_ADD_I8_COMMIT,
    RBC_SUB_I8_COMMIT,
    RBC_MUL_I8_COMMIT,
    RBC_LOAD_ATTR_BRANCH_IC,
    RBC_LOAD_SUBSCR_BRANCH,

    /* RAISE A, B: B = 0 raises R[A]; B = 1 fails an assert with message R[A]; B = 2 without one. */
    RBC_RAISE,

    /*
     * Suspension (generators, coroutines, async generators). Only code with
     * RegCode::suspendable contains these; it always runs through
     * RegVM__resume_generator().
     *   YIELD A, B:        suspend producing R[A] (None when B = 1); resumes at pc + 1.
     *   YIELD_RESUME A:    R[A] = the value sent into the suspension.
     *   GET_AWAITABLE A, B: R[A] = the iterator `await R[B]` drives.
     *   AWAIT A:           delegate to iterator R[A] (await / yield from); each
     *                      suspension resumes at this same pc. R[A] = the result.
     *   GET_AITER A, B:    R[A] = R[B].__aiter__().
     *   GET_ANEXT A, B:    R[A] = R[B].__anext__().
     *   END_ASYNC_FOR sBx: end of `async for` on StopAsyncIteration, else re-raise.
     *   ASYNC_WITH_ENTER A, B: R[A..A+2] = __aexit__, manager, manager.__aenter__().
     *   ASYNC_WITH_EXIT A, B:  R[A] = R[A](R[A+1], exc_type, exc, None); B = 1 passes
     *                      the exception being handled, B = 0 passes None.
     */
    RBC_YIELD,
    RBC_YIELD_RESUME,
    RBC_GET_AWAITABLE,
    RBC_AWAIT,
    RBC_GET_AITER,
    RBC_GET_ANEXT,
    RBC_END_ASYNC_FOR,
    RBC_ASYNC_WITH_ENTER,
    RBC_ASYNC_WITH_EXIT,
    /*
     * Exception handling. BEGIN_TRY sBx pushes a frame exception entry whose
     * handler is pc + sBx; an exception raised while it is active jumps there.
     *   END_TRY:            pop the innermost entry.
     *   HANDLE_EXCEPTION:   move the in-flight exception into the innermost entry.
     *   EXCEPTION_MATCH A, B: R[A] = handled exception matches class(es) R[B].
     *   PUSH_EXCEPTION A:   R[A] = the exception being handled.
     *   RE_RAISE:           re-raise the exception being handled.
     */
    RBC_BEGIN_TRY,
    RBC_END_TRY,
    RBC_HANDLE_EXCEPTION,
    RBC_EXCEPTION_MATCH,
    RBC_PUSH_EXCEPTION,
    RBC_RE_RAISE,

    /*
     * Module, class-body and dynamic (exec/eval) code. Bx is a names index unless
     * noted.
     *   PRINT_EXPR A:           REPL echo of R[A].
     *   LOAD_NAME A, Bx / STORE_NAME A, Bx / DELETE_NAME Bx: frame locals
     *                           (dict or proxy), then globals, then builtins.
     *   LOAD_CLASS_GLOBAL A, Bx: class body namespace, then globals, then builtins.
     *   IMPORT_PATH A, Bx:      R[A] = import of the path in constant Bx.
     *   IMPORT_STAR A:          from R[A] import *.
     *   BEGIN_CLASS A, Bx:      R[A] (base or None) becomes the new class, which is
     *                           the current class until END_CLASS.
     *   END_CLASS A, Bx:        bind R[A] (the possibly decorated class) as global Bx.
     *   STORE_CLASS_ATTR A, Bx: current_class.Bx = R[A].
     *   ADD_CLASS_ANNOTATION A, Bx: record annotation R[A] for Bx.
     */
    RBC_PRINT_EXPR,
    RBC_LOAD_NAME,
    RBC_STORE_NAME,
    RBC_DELETE_NAME,
    RBC_LOAD_CLASS_GLOBAL,
    RBC_IMPORT_PATH,
    RBC_IMPORT_STAR,
    RBC_BEGIN_CLASS,
    RBC_END_CLASS,
    RBC_STORE_CLASS_ATTR,
    RBC_ADD_CLASS_ANNOTATION,
    /*
     *   BUILD_SET A, B, C:      R[A] = set(R[B..B+C)).
     *   SET_ADD A, B:           R[A].add(R[B]).
     *   UNARY_STAR A, B, C:     R[A] = star wrapper of R[B] at level C (*x / **x).
     *   CALL_VARGS A, B, C:     CALL whose window may contain star wrappers.
     *   WITH_ENTER A, B:        R[A] = R[B].__enter__().
     *   WITH_EXIT A:            R[A].__exit__().
     */
    RBC_BUILD_SET,
    RBC_SET_ADD,
    RBC_UNARY_STAR,
    RBC_CALL_VARGS,
    RBC_WITH_ENTER,
    RBC_WITH_EXIT,

    RBC_FOR_UNPACK,
    /* Shared lexical bindings: local Bx names a cell; MAKE/DELETE use A. */
    RBC_MAKE_CELL,
    RBC_LOAD_DEREF,
    RBC_STORE_DEREF,
    RBC_DELETE_DEREF,
    RBC_STORE_CLOSURE,
    /* POS A, B: R[A] = +R[B]. */
    RBC_POS,
    RBC__COUNT,
} RegOpcode;

#if defined(__cplusplus)
static_assert(RBC__COUNT <= 256, "register opcode must fit in 8 bits");
static_assert(sizeof(RegBytecode) == 4, "register bytecode word must stay 32-bit");
#else
_Static_assert(RBC__COUNT <= 256, "register opcode must fit in 8 bits");
_Static_assert(sizeof(RegBytecode) == 4, "register bytecode word must stay 32-bit");
#endif

#define RBC_OP(i) ((RegOpcode)((i) & 0xFFu))
#define RBC_A(i) ((uint8_t)(((i) >> 8) & 0xFFu))
#define RBC_B(i) ((uint8_t)(((i) >> 16) & 0xFFu))
#define RBC_C(i) ((uint8_t)(((i) >> 24) & 0xFFu))
#define RBC_I8(i) ((int8_t)RBC_C(i))
#define RBC_BX(i) ((uint16_t)(((i) >> 16) & 0xFFFFu))
#define RBC_SBX(i) ((int16_t)RBC_BX(i))
#define RBC_AX(i) ((uint32_t)((i) >> 8))

#define RBC_ABC(op, a, b, c)                                                                      \
    ((RegBytecode)((uint32_t)(op) | ((uint32_t)(uint8_t)(a) << 8) |                               \
                   ((uint32_t)(uint8_t)(b) << 16) | ((uint32_t)(uint8_t)(c) << 24)))
#define RBC_ABX(op, a, bx)                                                                         \
    ((RegBytecode)((uint32_t)(op) | ((uint32_t)(uint8_t)(a) << 8) |                               \
                   ((uint32_t)(uint16_t)(bx) << 16)))
#define RBC_ASBX(op, a, sbx) RBC_ABX((op), (a), (uint16_t)(int16_t)(sbx))
#define RBC_AX_ENCODE(op, ax) ((RegBytecode)((uint32_t)(op) | ((uint32_t)(ax) << 8)))

/*
 * Three-address attribute forms. When C has its high bit set, the name index
 * is B (< 256) and the object is register C & 0x7F (< 128): LOAD_ATTR sets
 * A = R[obj].name, LOAD_METHOD sets A, A+1 = method, self of R[obj], and
 * STORE_ATTR does R[obj].name = R[A]. Otherwise the in-place forms apply
 * (object in A, or A+1 for STORE_ATTR, name in Bx), which therefore carry
 * name indices below 0x8000 in builds with three-address forms. Inline caches
 * and quickening only rewrite the opcode byte, so every quickened variant
 * keeps the operand layout.
 *
 * The lowering only emits them without the JIT: its native frontend and
 * callee pattern matchers expect the in-place shapes, and there every
 * decoder reads Bx unchanged.
 */
#ifndef TINYPY_REG_THREE_ADDRESS
#if defined(TINYPY_ENABLE_JIT) && TINYPY_ENABLE_JIT
#define TINYPY_REG_THREE_ADDRESS 0
#else
#define TINYPY_REG_THREE_ADDRESS 1
#endif
#endif
#define RBC_ATTR3_FLAG 0x80u
#define RBC_ATTR3_MAX_OBJECT 0x7Fu
#define RBC_ATTR3_MAX_NAME 0xFFu
#define RBC_ATTR_MAX_INPLACE_NAME (TINYPY_REG_THREE_ADDRESS ? 0x7FFFu : 0xFFFFu)
#define RBC_ATTR_IS3(i) (TINYPY_REG_THREE_ADDRESS && (RBC_C(i) & RBC_ATTR3_FLAG) != 0)
#define RBC_ATTR_NAME(i) (RBC_ATTR_IS3(i) ? (uint32_t)RBC_B(i) : (uint32_t)RBC_BX(i))
#define RBC_ATTR_OBJECT(i, in_place) \
    (RBC_ATTR_IS3(i) ? (uint32_t)(RBC_C(i) & RBC_ATTR3_MAX_OBJECT) : (uint32_t)(in_place))
#define RBC_ATTR3(op, a, name, object) RBC_ABC((op), (a), (name), RBC_ATTR3_FLAG | (uint32_t)(object))

#define REG_ADAPTIVE_WARMUP 3u
#define REG_ADAPTIVE_MISS_LIMIT 2u
#define REG_IC_NONE UINT16_MAX

typedef enum RegCompareCode {
    REG_CMP_LT = 0,
    REG_CMP_LE = 1,
    REG_CMP_EQ = 2,
    REG_CMP_NE = 3,
    REG_CMP_GT = 4,
    REG_CMP_GE = 5,
} RegCompareCode;

#define REG_CMP_BRANCH_TRUE 0x80u
#define REG_CMP_BRANCH_CODE_MASK 0x07u

typedef enum RegInlineCacheKind {
    REG_IC_KIND_NONE = 0,
    REG_IC_KIND_GLOBAL,
    REG_IC_KIND_ATTR,
    REG_IC_KIND_METHOD,
    REG_IC_KIND_CALL,
    REG_IC_KIND_STORE_ATTR,
} RegInlineCacheKind;

/*
 * STORE_ATTR on a shape-backed instance. guard0 is the expected Shape*, index0
 * the slot. A transition additionally moves the instance to Shape* guard1 and
 * only applies while the storage has spare capacity (no reallocation).
 * DESCRIPTOR instead uses slot = class attribute, guard1 = resolved __set__;
 * version0 guards both dictionaries. The ATTR descriptor variants similarly
 * keep the resolved __get__ in guard1 and the descriptor in slot.
 */
typedef enum RegStoreAttrCacheVariant {
    REG_STORE_ATTR_CACHE_NONE = 0,
    REG_STORE_ATTR_CACHE_SLOT,
    REG_STORE_ATTR_CACHE_TRANSITION,
    REG_STORE_ATTR_CACHE_DESCRIPTOR,
} RegStoreAttrCacheVariant;

typedef enum RegGlobalCacheVariant {
    REG_GLOBAL_CACHE_NONE = 0,
    REG_GLOBAL_CACHE_GLOBAL,
    REG_GLOBAL_CACHE_BUILTIN,
} RegGlobalCacheVariant;

typedef enum RegAttrCacheVariant {
    REG_ATTR_CACHE_NONE = 0,
    REG_ATTR_CACHE_INSTANCE_FIRST,
    REG_ATTR_CACHE_SHAPE_SLOT,
    REG_ATTR_CACHE_PROPERTY,
    REG_ATTR_CACHE_FUNCTION,
    REG_ATTR_CACHE_NATIVE_FUNCTION,
    REG_ATTR_CACHE_STATICMETHOD,
    REG_ATTR_CACHE_CLASSMETHOD,
    REG_ATTR_CACHE_CLASS_VALUE,
    REG_ATTR_CACHE_DATA_DESCRIPTOR,
    REG_ATTR_CACHE_DESCRIPTOR,
} RegAttrCacheVariant;

typedef enum RegMethodCacheVariant {
    REG_METHOD_CACHE_NONE = 0,
    REG_METHOD_CACHE_BIND_SELF,
    REG_METHOD_CACHE_STATIC,
    REG_METHOD_CACHE_CLASS,
    /* module.name found in the module namespace (guard0 = NameDict*, version1 =
     * its version, index0 = its slot); the module type does not define name. */
    REG_METHOD_CACHE_MODULE_ATTR,
} RegMethodCacheVariant;

/*
 * CONSTRUCT: calling a Python class whose __new__ is object.__new__ and whose
 * __init__ is a simple Python function taking argc + 1 arguments. type is the
 * class, guard0 its type object, guard1 the __init__ FuncDecl, slot points at
 * the class's resolved __init__ (py_TypeInfo::cached_init) and version0 is the
 * type_version the resolution is valid for.
 */
typedef enum RegCallCacheVariant {
    REG_CALL_CACHE_NONE = 0,
    REG_CALL_CACHE_NATIVE,
    REG_CALL_CACHE_PY_SIMPLE,
    REG_CALL_CACHE_DECL_CFUNC_SIMPLE,
    REG_CALL_CACHE_CONSTRUCT,
    /* A native type without __init__ (str, int, float, ...): guard0 is the type
     * object, guard1 its native __new__, version0 the type_version. */
    REG_CALL_CACHE_NATIVE_TYPE,
} RegCallCacheVariant;

/*
 * Compact per-PC adaptive state. Most instructions only pay for this structure;
 * larger inline-cache payloads are allocated only for sites that specialize.
 */
typedef struct RegRuntimeSite {
    uint32_t profile;
    uint16_t cache_index;
    uint16_t feedback_index;
    uint16_t loop_index;
    uint8_t streak;
    uint8_t misses;
} RegRuntimeSite;

/* CALL/PY_SIMPLE: consult the live callee's trivial_return descriptor. */
#define REG_CALL_FLAG_RETURN 1u

/*
 * Side-table cache used by global/attribute/method/call specializations.
 * Pointers into NameDict storage are always guarded by an owning dictionary
 * version or VM::type_version before dereference.
 */
typedef struct RegInlineCache {
    uint8_t kind;
    uint8_t variant;
    uint8_t flags;
    uint8_t reserved0;
    py_Type type;
    uint16_t argc;
    uint64_t version0;
    uint64_t version1;
    uintptr_t guard0;
    uintptr_t guard1;
    uint32_t index0;
    uint32_t index1;
    py_TValue* slot;
} RegInlineCache;

typedef enum RegLowerStatus {
    REG_LOWER_OK = 0,
    REG_LOWER_UNSUPPORTED,
    REG_LOWER_INVALID_BYTECODE,
    REG_LOWER_STACK_MISMATCH,
    REG_LOWER_TOO_MANY_REGISTERS,
    REG_LOWER_JUMP_TOO_FAR,
    REG_LOWER_OOM,
} RegLowerStatus;

typedef struct RegLowerError {
    RegLowerStatus status;
    int32_t bytecode_ip;
    char message[192];
} RegLowerError;

typedef struct RegProfileSite RegProfileSite;
typedef struct RegLoopProfile RegLoopProfile;

/* Sparse replay of scalar local assignments removed from the fast path.
 * Entries are sorted by (pc, literal_ip); only the tracing slow path reads them. */
typedef struct RegTraceStore {
    int32_t pc, literal_ip;
} RegTraceStore;
typedef struct RegTraceStores {
    uint32_t count;
    RegTraceStore entries[];
} RegTraceStores;

/* A try entry open at some pc (RegCode::try_nodes). */
typedef struct RegTryNode {
    int32_t handler;  /* its handler's pc */
    uint16_t parent;  /* the entry below it, 0 for none */
    uint8_t depth;    /* the entries open with it, itself included */
    uint8_t handling; /* its HANDLE_EXCEPTION has run: it holds the exception being handled */
} RegTryNode;

typedef struct RegCode {
    /* The body contains a try region (BEGIN_TRY). */
    bool has_handlers;
    /* The body can suspend (YIELD / AWAIT): generator, coroutine or async generator. */
    bool suspendable;
    /*
     * Never handed to the native JIT. Its CFG/escape analyses do not model
     * exception edges or suspension, so such bodies stay interpreted.
     */
    bool no_jit;
    c11_vector /*T=RegBytecode*/ code;
    c11_vector /*T=int32_t*/ source_ip;
    c11_vector /*T=RegRuntimeSite*/ runtime_sites;
    c11_vector /*T=RegInlineCache*/ inline_caches;
    c11_vector /*T=RegProfileSite*/ profile_sites;
    c11_vector /*T=RegLoopProfile*/ loop_profiles;
    uint16_t nregs;
    uint16_t max_stack;
    uint16_t temp_base;
    /* co->nlocals: the registers locals(), f_locals and exec/eval reach (by
     * name); the rest are the compiler's own. UINT16_MAX when unknown. */
    uint16_t nlocals;
    uint16_t max_call_window;
    /* Indexed by compiler bytecode ip. The call consumes all live temporaries
     * at or above its window; an interpreted caller may lend this storage. */
    uint8_t* inplace_calls;
    /* Indexed by register pc: REG_FUSE_* (regfusion.h), decided at preparation. */
    uint8_t* fusion;
    /* Zero, or the instruction implementing a side-effect-free return. Kept
     * on the callee, not in an unrooted IC that can outlive the function. */
    RegBytecode trivial_return;
    uint32_t quickened_count;
    uint32_t superinstruction_count;
    uint32_t function_entries;
    uint16_t function_hotness;
    uint8_t function_jit_state;
    /* The native JIT: some compiled call site calls this function without
     * inlining it, so its frameless body is worth building (compile_fast_body). */
    uint8_t jit_fast_wanted;
    /*
     * Native code installed by the JIT backend for this body (opaque, owned by
     * the backend), or NULL. The backend is told through RegJit__release_code()
     * before the RegCode dies, so this never dangles.
     */
    void* jit_code;
    RegTraceStores* trace_stores;
    /*
     * has_handlers bodies: per pc, the handler an exception raised there lands
     * in (the innermost try entry open at that pc, one whose HANDLE_EXCEPTION
     * has not run), -1 for none (RegCode__handler_of). The try entries open at
     * a pc are the same on every path to it; NULL when they are not, and such
     * a body is never compiled (no_jit). The native JIT reads it as the
     * implicit edge from every instruction that may raise to its handler.
     */
    int32_t* handler_of;
    /*
     * With handler_of: the try entries open at each pc, as a node of a tree
     * whose paths are those stacks (try_nodes[try_at[pc]] is the innermost,
     * node 0 none). Native code never touches the frame's exception entries:
     * it leaves the frame with the stack of the pc where it was entered,
     * which its exits turn into the stack of the pc they resume at.
     */
    uint16_t* try_at;
    struct RegTryNode* try_nodes;
    /* Scalar banks that may be virtual across calls (hir_opt.h PyHirBanks),
     * for RegVM__force_frame; NULL if none. */
    struct RegFrameState* frame_state;
    /*
     * Tail-call dispatch (perf.h TINYPY_REGVM_DISPATCH_TAILCALL): the threaded
     * code, code.length RegEntry records {handler, word, source ip} (regvm.c),
     * built on first execution and kept in step with in-place opcode
     * rewrites; the second array (slow-mode entries) exists only once tracing
     * started. NULL otherwise.
     */
    void* handlers;
    void* slow_handlers;
    void* prof_handlers; /* JIT builds: the profiling handler set (reg_hp_*) */
    /*
     * The native JIT, while the body is profiled (jitbridge.c, profiled_entry):
     * a profile is of calls of one kind, the types of their arguments
     * (RegJit__args_kind; 0: none yet, or not looked at). A call that brings
     * another kind is not put down next to them (a code compiled from both is
     * for neither): `jit_profile_skip` is its frame (only ever compared; the
     * profile's records look at it, regprofile.c), until the others have
     * come REG_PROFILE_OTHERS times in a row, when the profile begins again
     * with theirs. `jit_profile_fixed`: the kind is the one the function's
     * second code is wanted for, and stays.
     */
    uint64_t jit_profile_kind;
    const void* jit_profile_skip;
    uint8_t jit_profile_others;   /* calls of other kinds since the last one of the profile's */
    uint8_t jit_profile_switches; /* how often the profile began again (REG_PROFILE_SWITCHES: any kind from then on) */
    uint8_t jit_profile_asks;     /* how often a loop of the frame not profiled asked for code... */
    uint8_t jit_profile_fixed;
    int32_t jit_profile_asked;    /* ...and that loop's header */
} RegCode;

/* The pc of the handler an exception raised at `pc` lands in, or -1. */
static inline int32_t RegCode__handler_of(const RegCode* code, int pc) {
    return code->handler_of != NULL && pc >= 0 && pc < code->code.length ? code->handler_of[pc] : -1;
}

/* The innermost try entry open at `pc` (RegCode::try_nodes), or NULL for none. */
static inline const RegTryNode* RegCode__try_top(const RegCode* code, int pc) {
    if(code->try_at == NULL || pc < 0 || pc >= code->code.length || code->try_at[pc] == 0) return NULL;
    return &code->try_nodes[code->try_at[pc]];
}

/* The innermost try entry open at `pc` is a handler's: an END_TRY there drops
 * the exception it handled. */
static inline bool RegCode__try_handling(const RegCode* code, int pc) {
    const RegTryNode* top = RegCode__try_top(code, pc);
    return top != NULL && top->handling;
}

/* Frame state of a body with scalar banks: register numbers in its frame. */
typedef struct RegFrameState {
    uint8_t inspected;  /* X */
    uint8_t count;
    struct {
        uint8_t slot, bank, width, list, flag; /* flag 0: never virtual across a call */
        uint8_t cls; /* an instance of this class (hir_class.h): bank = class, nil, arguments */
        /* Nested tuples (PyHirBanks::shape): the outer components and, 4 bits
         * each, the width of a tuple whose items stand for one in the bank. */
        uint8_t outer;
        uint32_t shape;
    } banks[4];
} RegFrameState;

static inline uint32_t RegCode__trace_store_begin(const RegCode* code, int32_t pc) {
    uint32_t lo=0, hi=code->trace_stores ? code->trace_stores->count : 0;
    while(lo<hi) {
        uint32_t mid=lo+(hi-lo)/2u;
        if(code->trace_stores->entries[mid].pc<pc) lo=mid+1u;
        else hi=mid;
    }
    return lo;
}
static inline bool RegCode__trace_store_at(const RegCode* code, int32_t pc) {
    if(!code->trace_stores) return false;
    uint32_t i=RegCode__trace_store_begin(code,pc);
    return i<code->trace_stores->count && code->trace_stores->entries[i].pc==pc;
}

void RegCode__ctor(RegCode* self);
void RegCode__dtor(RegCode* self);
RegCode* RegCode__new(void);
void RegCode__delete(RegCode* self);

/*
 * Lower the compiler's stack bytecode into register bytecode, the only form
 * that executes. A CodeObject that cannot be lowered (malformed bytecode, or
 * exhausting the 8-bit register space) cannot run; the caller raises.
 */
bool RegCode__lower(RegCode* out, const CodeObject* co, RegLowerError* error);

/* Lower a function with precise knowledge of arguments that are bound at entry. */
bool RegCode__lower_function(RegCode* out, const FuncDecl* decl, RegLowerError* error);
struct PyHirParser;
/* Only succeeds if the verified parser-origin SSA was actually emitted. */
bool RegCode__lower_parser_function(RegCode* out, const FuncDecl* decl,
                                    const struct PyHirParser* seed, RegLowerError* error);

/* Validate register bounds, pool indices and control-flow targets. */
bool RegCode__verify(const RegCode* code, const CodeObject* co, RegLowerError* error);

/* Distance from FOR_* to an unpack of its item, or zero when not fusible. */
int RegCode__iter_unpack_offset(const RegCode* code, int32_t pc);

/* Build compact runtime-site state and run static register-bytecode peepholes. */
bool RegCode__prepare_runtime(RegCode* code, const CodeObject* co, RegLowerError* error);

/* Drop all runtime specialization state while preserving lowered bytecode. */
void RegCode__reset_runtime(RegCode* code);

/* Drop execution/JIT feedback without changing quickened bytecode or ICs. */
void RegCode__reset_profile(RegCode* code);

const char* RegOpcode__name(RegOpcode op);
const char* RegLowerStatus__name(RegLowerStatus status);

#ifdef __cplusplus
}  // extern "C"
#endif
