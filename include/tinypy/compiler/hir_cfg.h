#pragma once

/* Constructors re-verify every HIR graph they produce (CFG, operand SSA,
 * frame versions, control overlay, dominance). The checks replay entire
 * graphs and dominated lowering time, so release builds trust the
 * constructors; debug builds and the standalone HIR tests keep them. The
 * public verifiers remain available to tests, tools and dis.flow(). */
#ifndef PK_HIR_VERIFY
#ifdef NDEBUG
#define PK_HIR_VERIFY 0
#else
#define PK_HIR_VERIFY 1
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

typedef struct PyHirCfg {
    const CodeObject* source;
    PyHirBlock* blocks;
    int32_t block_count;
    /* Per-operation views used by the existing register emitter. */
    int32_t* depth;
    uint8_t* leader;
    uint8_t* bound_reads; /* One bit per source operation requiring a local read. */
    int32_t max_stack;
    int32_t max_canonical_stack;
    bool has_handlers;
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
bool PyHirCfg__flow_source(const CodeObject* co, const struct PyHirSourceOp* op, PyHirFlow* out);
