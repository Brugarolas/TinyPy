#pragma once

#include "tinypy/compiler/hir_ssa.h"

#ifndef TINYPY_HIR_FRAME_DSE
#define TINYPY_HIR_FRAME_DSE 1
#endif
#ifndef TINYPY_HIR_LOCAL_PROPAGATION
#define TINYPY_HIR_LOCAL_PROPAGATION 1
#endif

/* Compact, transient lowering plan. The source stream and its offsets remain
 * unchanged. A dropped definition is represented only by an abstract operand
 * slot until its last (non-observing) use; it never becomes a VM register. */
typedef enum PyHirRewriteKind {
    PY_HIR_KEEP = 0,
    PY_HIR_FOLD_BOOL,
    PY_HIR_FOLD_I16,
    PY_HIR_FOLD_BRANCH,
    PY_HIR_DROP_VALUE,
    PY_HIR_DROP_STORE,
    PY_HIR_FOLD_LOCAL_BOOL, /* trace slow path re-evaluates the local */
    PY_HIR_VIRTUAL_BUILD,
    PY_HIR_VIRTUAL_UNPACK,
    PY_HIR_REUSE_VALUE, /* value: SSA definition ID; legacy_index only for fallback */
    PY_HIR_REUSE_HOIST, /* dedicated immutable register */
    PY_HIR_VIRTUAL_PEEK, /* project without ending the virtual lifetime */
    PY_HIR_VIRTUAL_MATERIALIZE, /* last use; value encodes original build opcode */
    PY_HIR_VIRTUAL_LOCAL_BUILD, /* guarded build/store/load/unpack region */
    PY_HIR_VIRTUAL_LOCAL_SKIP, /* remaining operations emitted by the build */
    PY_HIR_PEA_START, PY_HIR_PEA_SKIP, PY_HIR_PEA_ACTIVE,
    PY_HIR_PEA_PROJECT, PY_HIR_PEA_FLUSH, PY_HIR_PEA_END,
    /* Unguarded scalar replacement where the frame is clean (PyHirBanks). */
    PY_HIR_SCALAR_START,   /* BUILD_TUPLE/BUILD_LIST: copy the components into the bank */
    PY_HIR_SCALAR_SKIP,    /* emits nothing: the binding's store, a projection's load and key */
    PY_HIR_SCALAR_PROJECT, /* LOAD_SUBSCR p[immediate]: the bank register */
    PY_HIR_SCALAR_STORE,   /* STORE_SUBSCR p[immediate] = v (STORE_ATTR p.f = v): moves v into the bank */
    PY_HIR_SCALAR_CLASS,   /* the class a virtual construction calls: loaded into bank register 0 */
    PY_HIR_SCALAR_INNER,   /* BUILD_TUPLE of a nested tuple: its items into the bank from register immediate */
    /* GVN: the value fast local `value` holds (it was stored there and is
     * unchanged): its register, like LOAD_FAST. The operands are not read. */
    PY_HIR_REUSE_LOCAL,
    PY_HIR_REWRITE_LAST = PY_HIR_REUSE_LOCAL,
} PyHirRewriteKind;

typedef struct PyHirRewrite {
    union { int16_t immediate; uint16_t value; };
    uint8_t kind;
    union { uint8_t inputs; uint8_t legacy_index; };
} PyHirRewrite;

/*
 * Scalar banks (hir_ea.c, clean partial escape analysis): a tuple, list or
 * instance of a virtual class (hir_class.h) bound to a local whose
 * components live in the bank registers while the
 * local's slot is not written. ops[ip] names the binding (PY_HIR_BANK_INDEX
 * bits) and says whether the bank must stay reserved across the operation
 * (PIN) and whether the binding is materialized into its slot just before
 * it (FLUSH). NULL ops: no banks.
 */
#define PY_HIR_BANK_MAX 4u
enum {
    PY_HIR_BANK_INDEX = 3u,
    PY_HIR_BANK_PIN = 4u,
    PY_HIR_BANK_FLUSH = 8u,
    PY_HIR_BANK_COND = 16u, /* the flush only if the binding's flag says it is virtual */
    PY_HIR_BANK_KILL = 32u, /* after the operation (a store to the local): flag = real */
    PY_HIR_BANK_LOAD = 64u, /* a tuple local guard unpacks the binding into the bank */
};
/*
 * Frame state registers (below the allocator's base, reserved for the whole
 * function, set by a prologue at entry): X, then one flag per binding that
 * uses one. A flag is False while its binding is virtual (the local's slot is
 * stale) and True otherwise; X becomes True when the frame is inspected or a
 * global event invalidates the fast copy (RegVM__force_frame), and the range
 * guard resets it. Both let a binding stay virtual across calls: whatever
 * reads the frame's locals materializes it first.
 */
typedef struct PyHirBanks {
    uint8_t* ops;
    uint8_t count;
    uint8_t slot[PY_HIR_BANK_MAX], width[PY_HIR_BANK_MAX], list[PY_HIR_BANK_MAX];
    /* An instance of a virtual class (hir_class.h: its id), else 0. Its bank
     * is the CALL's window: the class, a nil slot, then the arguments. */
    uint8_t cls[PY_HIR_BANK_MAX];
    /* The START's operands (outer) and, 4 bits each, the width of a nested
     * tuple flattened in place of one (0: a plain value): its items take
     * that many bank registers. */
    uint8_t outer[PY_HIR_BANK_MAX];
    uint32_t shape[PY_HIR_BANK_MAX];
    uint8_t flagged;     /* bit j: binding j uses a flag register */
    bool state;          /* the function needs the state registers (X at least) */
    uint16_t state_base; /* X; flag j at state_base + 1 + j (set by the lowering) */
} PyHirBanks;

/* Caller owns the output plan (one entry per source instruction) and live
 * block array and flattened parameter liveness (in CFG block order).
 * Scratch lives in the SSA arena. Outputs are consumed only on success. */
bool PyHirOpt__plan(const PyHirSsa* ssa, FrontendArena* scratch,
                    PyHirRewrite* plan, uint8_t* live_blocks, uint8_t* live_params);
uint32_t PyHirOpt__parameter_count(const PyHirCfg* cfg);

/* Cheap filter for the optional whole-function optimization pass. */
bool PyHirOpt__candidate(const PyHirCfg* cfg);
