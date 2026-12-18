#pragma once

#include "tinypy/compiler/hir_cfg.h"

#ifndef TINYPY_HIR_GLOBAL_SSA
#define TINYPY_HIR_GLOBAL_SSA 1
#endif
#ifndef TINYPY_HIR_SPECIAL_SCCP
#define TINYPY_HIR_SPECIAL_SCCP 1
#endif
#ifndef TINYPY_HIR_OPTIMIZE
#define TINYPY_HIR_OPTIMIZE 1
#endif

/* Structural cursors are not physical register windows. Optional analyses
 * retain the bounded 256-entry cursor and their original size budgets. */
#define PY_HIR_OPT_MAX_OPS 8192u
#define PY_HIR_OPT_MAX_STACK 256u
#define PY_HIR_STRUCT_MAX_CURSOR UINT16_MAX
/* Widest tuple or list that escape analysis (hir_ea.h) and SCCP's
 * aggregate facts (hir_sccp.inc) keep as scalars. */
#define PY_HIR_EA_MAX_WIDTH 8u

/* Operand IDs are one-based; zero is never a definition. Observable frame
 * locations additionally have a separate, conservative version SSA graph. */
struct PyHirLocals;
struct PyHirControl;
typedef uint32_t PyHirValueId;
typedef enum PyHirEffect {
    PY_HIR_EFFECT_RAISE = 1u << 0,
    PY_HIR_EFFECT_ALLOCATE = 1u << 1,
    PY_HIR_EFFECT_READ_HEAP = 1u << 2,
    PY_HIR_EFFECT_WRITE_HEAP = 1u << 3,
    PY_HIR_EFFECT_READ_FRAME = 1u << 4,
    PY_HIR_EFFECT_WRITE_FRAME = 1u << 5,
    PY_HIR_EFFECT_CALL = 1u << 6,
    PY_HIR_EFFECT_CONTROL = 1u << 7,
    PY_HIR_EFFECT_SUSPEND = 1u << 8,
} PyHirEffect;

typedef enum PyHirTruth {
    PY_HIR_TRUTH_UNKNOWN = 0,
    PY_HIR_TRUTH_FALSE,
    PY_HIR_TRUTH_TRUE,
} PyHirTruth;

/* Finite union of common exact runtime tags, zero means untracked/top.
 * Unknown user classes never become a finite builtin set. */
typedef enum PyHirTypeSet {
    PY_HIR_T_NONE = 1u << 0, PY_HIR_T_BOOL = 1u << 1,
    PY_HIR_T_INT = 1u << 2, PY_HIR_T_FLOAT = 1u << 3,
    PY_HIR_T_STR = 1u << 4, PY_HIR_T_BYTES = 1u << 5,
    PY_HIR_T_LIST = 1u << 6, PY_HIR_T_TUPLE = 1u << 7,
    PY_HIR_T_DICT = 1u << 8, PY_HIR_T_SLICE = 1u << 9,
    PY_HIR_T_FUNCTION = 1u << 10,
    PY_HIR_T_FAST_TRUTH = PY_HIR_T_NONE | PY_HIR_T_BOOL | PY_HIR_T_INT | PY_HIR_T_FLOAT,
} PyHirTypeSet;

typedef struct PyHirFact {
    int64_t integer; /* valid only when integer_known is set */
    py_Type type; /* valid only when exact is set */
    uint16_t types;
    uint8_t exact;
    uint8_t truth; /* only immutable scalar truth, as defined by RegVM */
    uint8_t defined; /* SCCP: zero is bottom, not an unknown runtime value */
    uint8_t integer_known;
} PyHirFact;

typedef struct PyHirSsaOp {
    uint32_t operand_base;
    PyHirValueId result_base;
    /* Two 32-bit groups. Counts include 256; effects currently use nine bits.
     * These fields are internal, never serialized or interpreted as raw words. */
    uint32_t arg : 16;
    uint32_t opcode : 8;
    uint32_t folded_truth : 2;
    uint32_t present : 1;
    uint32_t operand_count : 9;
    uint32_t result_count : 9;
    uint32_t effects : 9;
} PyHirSsaOp;
enum {
    PY_HIR_OPCODE_COUNT = 0
#define OPCODE(name) + 1
#include "tinypy/xmacros/opcodes.h"
#undef OPCODE
};
_Static_assert(PY_HIR_OPCODE_COUNT <= 256, "SSA opcode must fit");
_Static_assert(sizeof(PyHirSsaOp) == 16, "compact SSA operation layout");
_Static_assert(PY_HIR_OPT_MAX_STACK <= 511u, "SSA operation counts must fit");
_Static_assert(PY_HIR_EFFECT_SUSPEND < 512u, "SSA effects must fit");

typedef struct PyHirSsaEdge {
    uint32_t argument_base;
    uint32_t opaque_base : 23; /* fresh canonical snapshot on a handler edge */
    uint32_t argument_count : 9;
} PyHirSsaEdge;
_Static_assert(sizeof(PyHirSsaEdge) == 8, "compact SSA edge layout");

typedef struct PyHirSsaBlock {
    PyHirValueId parameter_base;
    PyHirSsaEdge edges[2]; /* same order as CFG successors */
} PyHirSsaBlock;
_Static_assert(sizeof(PyHirSsaBlock) == 20, "compact SSA block layout");

typedef struct PyHirSsa {
    const PyHirCfg* cfg;
    PyHirSsaBlock* blocks;
    PyHirSsaOp* ops; /* indexed by original source IP */
    PyHirValueId* operands;
    uint32_t* fact_meta; /* indexed by value ID, including zero sentinel */
    int64_t* fact_integers; /* cold payload, absent if no integer facts are possible */
    uint32_t operand_count, value_count;
    const struct PyHirLocals* locals;
    const struct PyHirControl* control;
    /* [block] SCCP's local-fact analysis (functions with a versioned range
     * loop only): the frame may be traced, or a call may have run since the
     * range guard, at the block's entry. NULL when not computed: assume so. */
    const uint8_t* traced;
    bool opaque_control;
} PyHirSsa;

/* Keep hot lattice tags in a four-byte array. Integer payloads are read
 * only when their validity bit is set. PyHirFact is a decoded value, not
 * the layout used for the transient analysis table. */
#define PY_HIR_FACT_DEFINED UINT32_C(0x40000000)
#define PY_HIR_FACT_INTEGER UINT32_C(0x80000000)
#define PY_HIR_FACT_TYPE_MASK UINT32_C(0x7ff)
_Static_assert(PY_HIR_T_FUNCTION <= (1u << 10), "fact type set must fit");

static inline PyHirFact PyHirSsa__fact(const PyHirSsa* s, PyHirValueId id) {
    uint32_t m = s->fact_meta[id];
    int32_t type = (int32_t)(m & UINT32_C(0xffff));
    if(type > INT16_MAX) type -= 65536;
    return (PyHirFact){
        .integer = (m & PY_HIR_FACT_INTEGER) ? s->fact_integers[id] : 0,
        .type = (py_Type)type,
        .types = (uint16_t)((m >> 16) & PY_HIR_FACT_TYPE_MASK),
        .exact = (uint8_t)((m >> 27) & 1u),
        .truth = (uint8_t)((m >> 28) & 3u),
        .defined = (uint8_t)((m >> 30) & 1u),
        .integer_known = (uint8_t)((m >> 31) & 1u),
    };
}

static inline void PyHirSsa__set_fact(PyHirSsa* s, PyHirValueId id, PyHirFact fact) {
    if(fact.integer_known) s->fact_integers[id] = fact.integer;
    s->fact_meta[id] = (uint16_t)fact.type | ((uint32_t)fact.types << 16) |
        ((uint32_t)fact.exact << 27) | ((uint32_t)fact.truth << 28) |
        ((uint32_t)fact.defined << 30) | ((uint32_t)fact.integer_known << 31);
}

/* Optional, budgeted structural SSA. Special control carries explicit opaque
 * frame state; only passes that consume its state bindings may optimize it. */
bool PyHirSsa__build(PyHirSsa* out, FrontendArena* arena, const PyHirCfg* cfg);
bool PyHirSsa__verify(const PyHirSsa* ssa);
/* Verified operand graph and special-control state, without type inference
 * or frame SSA. Opaque control still disables speculative optimization. */
bool PyHirSsa__build_structural(PyHirSsa* out, FrontendArena* arena, const PyHirCfg* cfg);
struct PyHirSourceOp;
/* Finalize multi-block SSA from resolved parser operations. The compatibility
 * CFG is independently checked against the source before building operands. */
bool PyHirSsa__build_source(PyHirSsa* out, FrontendArena* arena, const PyHirCfg* cfg,
                          const struct PyHirSourceOp* source, int32_t count);
bool PyHirSsa__has_opaque_control(const PyHirCfg* cfg);
uint16_t PyHirSsa__effects(Opcode op);

/* Reachability after constant conditional branches. Caller provides
 * block_count bytes and block_count worklist entries. */
void PyHirSsa__reachable(const PyHirSsa* ssa, uint8_t* live, int32_t* work);

/* Versioned range loops (hir_version.c): the CALL at `ip` constructs an
 * instance of the class a GUARD_CTOR checked right before its callee's load,
 * at `*callee` (`LOAD_x C; GUARD_CTOR id; LOAD_x C; LOAD_NULL; arguments;
 * CALL`). Returns the class id (hir_class.h), else 0. Whether the arguments
 * can run code is the caller's question. */
uint8_t PyHirSsa__ctor_site(const PyHirSsa* s, int32_t ip, int32_t* callee);

/* Replay a non-terminating operation on an operand-ID stack.
 * The caller supplies 256 entries and the exact incoming depth. */
bool PyHirSsa__advance(const PyHirSsa* s, int32_t ip, PyHirValueId* stack, unsigned* depth);

/* Incremental parser-origin operand SSA for a bounded, single-entry,
 * straight-line body. Unsupported control invalidates the seed, not the
 * source program. The implicit operand cursor is frontend scratch only. */
typedef struct PyHirLinearBuilder {
    c11_vector ops, operands;
    PyHirValueId* cursor;
    uint32_t value_count;
    unsigned depth;
    bool active, terminated;
} PyHirLinearBuilder;

void PyHirLinear__init(PyHirLinearBuilder* b, bool enabled);
void PyHirLinear__emit(PyHirLinearBuilder* b, FrontendArena* arena, Opcode opcode, uint16_t arg);
bool PyHirLinear__finish(const PyHirLinearBuilder* b, PyHirSsa* out,
                         FrontendArena* arena, const PyHirCfg* cfg);
/* Populate analysis facts on a verified structural graph without rebuilding
 * its operand IDs. All mutable analysis data belongs to arena. */
bool PyHirSsa__analyze(PyHirSsa* s, FrontendArena* arena);
/* Lowering variants: identical facts, but the frame-version graph is only
 * built when an optimization can consume it. */
bool PyHirSsa__analyze_lean(PyHirSsa* s, FrontendArena* arena);
bool PyHirSsa__build_lean(PyHirSsa* out, FrontendArena* arena, const PyHirCfg* cfg);
