#pragma once

#include "tinypy/compiler/hir_ssa.h"

#ifndef PK_HIR_FRAME_DSE
#define PK_HIR_FRAME_DSE 1
#endif
#ifndef PK_HIR_LOCAL_PROPAGATION
#define PK_HIR_LOCAL_PROPAGATION 1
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
} PyHirRewriteKind;

typedef struct PyHirRewrite {
    union { int16_t immediate; uint16_t value; };
    uint8_t kind;
    union { uint8_t inputs; uint8_t legacy_index; };
} PyHirRewrite;

/* Caller owns the output plan (one entry per source instruction) and live
 * block array and flattened parameter liveness (in CFG block order).
 * Scratch lives in the SSA arena. Outputs are consumed only on success. */
bool PyHirOpt__plan(const PyHirSsa* ssa, FrontendArena* scratch,
                    PyHirRewrite* plan, uint8_t* live_blocks, uint8_t* live_params);
uint32_t PyHirOpt__parameter_count(const PyHirCfg* cfg);

/* Cheap filter for the optional whole-function optimization pass. */
bool PyHirOpt__candidate(const PyHirCfg* cfg);
