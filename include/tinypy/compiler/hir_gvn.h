#pragma once

#include "tinypy/compiler/hir_opt.h"

#ifndef TINYPY_HIR_GVN
#define TINYPY_HIR_GVN 1
#endif
/* Keep constants inside native loop regions by default: the JIT uses their
 * immediate values for specialization. Interpreter-only builds can hoist. */
#ifndef TINYPY_HIR_LICM
#define TINYPY_HIR_LICM (!TINYPY_ENABLE_JIT)
#endif

/* Literals LICM keeps in pinned registers (PY_HIR_REUSE_HOIST immediate). */
#define PY_HIR_HOIST_MAX 4u

/* Side information of a lowering plan beyond the per-operation rewrites:
 * LICM's hoisted literals and escape analysis's scalar banks. */
typedef struct PyHirHoist {
    /* The function's prologue loads literal_ip[k]'s literal into pinned
     * register hoist_reg + k (below the allocator's base everywhere); uses
     * inside loops read it there instead of loading it every iteration. */
    uint8_t count;
    int32_t literal_ip[PY_HIR_HOIST_MAX];
    PyHirBanks banks;
    /* [source op] in a block SCCP proved clean (hir_sccp.inc: after a range
     * guard, no call since): no line event can happen there, so the late
     * passes may drop instructions that only anchor one. NULL: none known. */
    uint8_t* quiet;
} PyHirHoist;

bool PyHirGvn__candidate(const PyHirCfg* cfg);
void PyHirGvn__plan(const PyHirSsa* s, FrontendArena* scratch,
                    PyHirRewrite* plan, const uint8_t* live_blocks,
                    const uint8_t* live_params);
bool PyHirLicm__candidate(const PyHirCfg* cfg);
bool PyHirLicm__plan(const PyHirSsa* s, FrontendArena* scratch, PyHirRewrite* plan,
                     const uint8_t* live_blocks, PyHirHoist* out);
