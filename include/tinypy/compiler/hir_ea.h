#pragma once

#include "tinypy/compiler/hir_opt.h"
#include "tinypy/compiler/hir.h"

#ifndef PK_HIR_GLOBAL_EA
#define PK_HIR_GLOBAL_EA 1
#endif

/* The guarded local transformation is interpreter-only until native
 * deoptimization can represent an unmaterialized observable local. */
#ifndef PK_HIR_ADVANCED_EA
#define PK_HIR_ADVANCED_EA 1
#endif
#ifndef PK_HIR_LOCAL_EA
#define PK_HIR_LOCAL_EA (!PK_ENABLE_JIT && !PK_ENABLE_WATCHDOG)
#endif
#if PK_HIR_LOCAL_EA && PK_ENABLE_JIT
#error "PK_HIR_LOCAL_EA requires an interpreter-only build"
#endif

/* Bounded, nonescaping aggregate families with disjoint lifetimes. Each
 * incoming allocation in a family has the same width and one unpack site.
 * (PY_HIR_EA_MAX_WIDTH, the widest one, is in hir_ssa.h: SCCP shares it.) */
bool PyHirEa__candidate(const PyHirCfg* cfg);
/* banks->ops (one byte per source operation, zeroed) receives the scalar
 * banks; pass NULL to plan without them. */
uint8_t PyHirEa__plan(const PyHirSsa* s, FrontendArena* scratch,
                     PyHirRewrite* plan, uint8_t* live_params, PyHirBanks* banks);
