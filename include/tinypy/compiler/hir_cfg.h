#pragma once

/* Constructors re-verify every HIR graph they produce (CFG, operand SSA,
 * frame versions, control overlay, dominance). The checks replay entire
 * graphs and dominated lowering time, so release builds trust the
 * constructors; debug builds and the standalone HIR tests keep them. The
 * public verifiers remain available to tests, tools and dis.flow(). */
#ifndef TINYPY_HIR_VERIFY
#ifdef NDEBUG
#define TINYPY_HIR_VERIFY 0
#else
#define TINYPY_HIR_VERIFY 1
#endif
#endif

#include "tinypy/compiler/arena_types.h"
#include "tinypy/objects/codeobject.h"

#define PY_HIR_DEPTH_UNKNOWN INT32_MIN

/* Transitional whole-body HIR: blocks borrow their operation spans from the
 * CodeObject. Their explicit entry parameters are the incoming operand slots;
 * locals remain observable frame locations, versioned by hir_locals.h. */
typedef enum PyHirEdgeKind {
    PY_HIR_EDGE_FALLTHROUGH,
    PY_HIR_EDGE_BRANCH,
    /* A synthetic reachability edge, not the complete exceptional CFG. */
    PY_HIR_EDGE_HANDLER_ENTRY,
} PyHirEdgeKind;

typedef struct PyHirEdge {
    int32_t block : 30;
    uint32_t kind : 2;
} PyHirEdge;
_Static_assert(sizeof(PyHirEdge) == 4, "compact CFG edge layout");

typedef struct PyHirBlock {
    int32_t start;
    int32_t end;
    int32_t parameter_count;
    uint8_t successor_count;
    PyHirEdge successors[2];
} PyHirBlock;
_Static_assert(sizeof(PyHirBlock) == 24, "compact CFG block layout");

/* The stack effect of a reachable operation, computed once while building the
 * CFG so later passes (SSA construction, replay) need not decode it again. */
typedef struct PyHirOpFlow {
    int32_t target;
    int16_t required_depth, fall_effect, branch_effect;
    uint8_t flags; /* PY_HIR_OP_FLOW_* */
} PyHirOpFlow;
#define PY_HIR_OP_FLOW_KNOWN 1u
#define PY_HIR_OP_FLOW_FALLTHROUGH 2u
#define PY_HIR_OP_FLOW_BRANCH 4u
#define PY_HIR_OP_FLOW_TERMINAL 8u

typedef struct PyHirCfg {
    const CodeObject* source;
    PyHirBlock* blocks;
    int32_t block_count;
    /* Per-operation views used by the existing register emitter. */
    int32_t* depth;
    uint8_t* leader;
    uint8_t* bound_reads; /* One bit per source operation requiring a local read. */
    PyHirOpFlow* flows;   /* Per operation; flags 0 when unreachable. NULL: compute. */
    int32_t max_stack;
    int32_t max_canonical_stack;
    bool has_handlers;
    /* Opaque only by its try statements: no with, cell, class or suspension
     * (escape analysis and range versioning handle that much). */
    bool handlers_only;
    /* PyHirSsa__has_opaque_control, decided by the builder: 0 unknown, 1 no, 2 yes. */
    uint8_t opaque_control;
    /* Reachable OP_GUARD_RANGE_LOOP operations (versioned range loops). */
    uint16_t range_guards;
    /* Reachable OP_GUARD_RESUME operations (after calls in their fast copies). */
    uint16_t resume_guards;
} PyHirCfg;

typedef struct PyHirFlow {
    int32_t required_depth; /* Minimum incoming operand slots, not the net delta. */
    int32_t fall_effect;
    int32_t branch_effect;
    int64_t target;
    bool has_fallthrough;
    bool has_branch;
    bool terminal;
} PyHirFlow;

typedef enum PyHirCfgStatus {
    PY_HIR_CFG_OK,
    PY_HIR_CFG_INVALID,
    PY_HIR_CFG_UNSUPPORTED,
    PY_HIR_CFG_STACK_MISMATCH,
    PY_HIR_CFG_OOM,
} PyHirCfgStatus;

typedef struct PyHirCfgError {
    PyHirCfgStatus status;
    int32_t ip;
    char message[160];
} PyHirCfgError;

/* The graph, analysis arrays and scratch storage belong to the caller's arena.
 * No heap-owned HIR or compiler metadata is retained by the VM. */
bool PyHirCfg__build(PyHirCfg* out, FrontendArena* arena, const CodeObject* co,
                     uint64_t entry_bound, PyHirCfgError* error);
struct PyHirSourceOp;
bool PyHirCfg__build_source(PyHirCfg* out, FrontendArena* arena, const CodeObject* co,
                           uint64_t entry_bound, const struct PyHirSourceOp* source,
                           int32_t count, PyHirCfgError* error);
bool PyHirCfg__verify(const PyHirCfg* cfg);
/* True only for the local read encoded by this operation (LOAD_FAST or
 * implicit self access). Unknown and untracked locals require a runtime check. */
static inline bool PyHirCfg__read_bound(const PyHirCfg* cfg, int32_t ip) {
    return (cfg->bound_reads[(uint32_t)ip >> 3] & (1u << ((uint32_t)ip & 7u))) != 0;
}
/* Definite entry bindings shared by lowering and inspection. */
uint64_t PyHirCfg__entry_bound(const FuncDecl* decl);
bool PyHirCfg__flow(const CodeObject* co, const Bytecode* bc, int32_t ip, PyHirFlow* out);
/* Analyze the persistent source operation at a stable ID. */
bool PyHirCfg__flow_at(const CodeObject* co, int32_t ip, PyHirFlow* out);
/* An operation with opaque frame state (see PyHirSsa__has_opaque_control). */
/* The opaque operations a try statement is made of. */
bool PyHirCfg__handler_opcode(Opcode op);
bool PyHirCfg__opaque_opcode(Opcode op);
/* The flow of a reachable operation of `cfg`: cached by the builder. */
static inline bool PyHirCfg__op_flow(const PyHirCfg* cfg, int32_t ip, PyHirFlow* out) {
    const PyHirOpFlow* f = cfg->flows ? &cfg->flows[ip] : NULL;
    if(!f || !(f->flags & PY_HIR_OP_FLOW_KNOWN)) return PyHirCfg__flow_at(cfg->source, ip, out);
    out->required_depth = f->required_depth;
    out->fall_effect = f->fall_effect;
    out->branch_effect = f->branch_effect;
    out->target = f->flags & PY_HIR_OP_FLOW_BRANCH ? f->target : 0;
    out->has_fallthrough = (f->flags & PY_HIR_OP_FLOW_FALLTHROUGH) != 0;
    out->has_branch = (f->flags & PY_HIR_OP_FLOW_BRANCH) != 0;
    out->terminal = (f->flags & PY_HIR_OP_FLOW_TERMINAL) != 0;
    return true;
}
bool PyHirCfg__flow_source(const CodeObject* co, const struct PyHirSourceOp* op, PyHirFlow* out);
