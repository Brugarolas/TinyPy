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

/* Side information of a lowering plan beyond the per-operation rewrites:
 * LICM's hoisted literal and escape analysis's scalar banks. */
typedef struct PyHirHoist {
    int32_t insertion_ip; /* before the preheader's last operation */
    int32_t literal_ip;
    int32_t loop_start, loop_end; /* source interval, end exclusive */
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
bool PyHirLicm__plan(const PyHirSsa* s, PyHirRewrite* plan,
                     const uint8_t* live_blocks, PyHirHoist* out);
