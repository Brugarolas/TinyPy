#pragma once

#include "tinypy/compiler/hir_control.h"
#include "tinypy/compiler/hir_observe.h"

/* Program points: before(ip)=2*ip+1, completed(ip)=2*ip+2. Node zero
 * is invalid. The final node represents exit (normal or exceptional).
 * Unlike block-only dominance, a throwing instruction's normal completion
 * does not dominate its exception edge. Branch-specific results still need
 * their SSA edge contract; dominance alone is not a license to speculate. */
typedef enum PyHirArcKind {
    PY_HIR_ARC_COMPLETE=1, PY_HIR_ARC_NORMAL, PY_HIR_ARC_BRANCH,
    PY_HIR_ARC_HANDLER_ENTRY, PY_HIR_ARC_EXCEPTION,
    PY_HIR_ARC_RESUME, PY_HIR_ARC_RESUME_THROW, PY_HIR_ARC_EXIT,
} PyHirArcKind;

typedef struct PyHirArc {
    uint32_t target;
    uint8_t kind;
} PyHirArc;

typedef struct PyHirDominance {
    uint32_t node_count, arc_count, exit;
    uint32_t* offsets; /* CSR, node_count+1 entries */
    PyHirArc* arcs;
    uint32_t* idom; /* zero for unreachable, entry dominates itself */
    uint32_t* preorder;
    uint32_t* subtree_end; /* exclusive */
} PyHirDominance;

static inline uint32_t PyHirDom__before(int32_t ip) { return 2u*(uint32_t)ip+1u; }
static inline uint32_t PyHirDom__completed(int32_t ip) { return 2u*(uint32_t)ip+2u; }

/* Optional analysis, bounded independently of structural lowering. Failure
 * leaves out empty. No optimization should infer anything from failure. */
bool PyHirDom__build(PyHirDominance* out, FrontendArena* arena, const PyHirSsa* s);
bool PyHirDom__verify(const PyHirDominance* d, const PyHirSsa* s);
bool PyHirDom__dominates(const PyHirDominance* d, uint32_t a, uint32_t b);
/* Verify operand availability at the consuming program point, including
 * saved suspension operands and canonical exception provenance. The graph
 * must have been built for this SSA; structural replay checks edge-specific
 * result contracts that cannot be represented by node dominance alone. */
bool PyHirDom__verify_values(const PyHirDominance* d, const PyHirSsa* s);

/* Backward may-liveness of observable frame slots. At a BEFORE point, a
 * potential observer consumes the incoming frame. A write kills the old
 * value only at its normal-completion point, never on a throwing edge.
 * This is a conservative input to future DSE, not permission to erase a
 * store: lowering and source-event constraints must also be satisfied. */
typedef struct PyHirFrameLiveness {
    uint64_t* live; /* indexed by program point */
    uint32_t node_count;
    uint8_t slots;
} PyHirFrameLiveness;

bool PyHirFrameLiveness__build(PyHirFrameLiveness* out, FrontendArena* arena,
                             const PyHirSsa* s, const PyHirDominance* d);

/* Fast-path liveness is usable only with trace replay of removed writes. */
uint16_t PyHirFrameLiveness__fast_flags(const PyHirSsa* s, int32_t ip);
bool PyHirFrameLiveness__build_fast(PyHirFrameLiveness* out, FrontendArena* arena,
                                  const PyHirSsa* s, const PyHirDominance* d);
