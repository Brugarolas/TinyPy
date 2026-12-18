#pragma once

#include "tinypy/interpreter/regbytecode.h"

#ifndef TINYPY_HIR_REGALLOC
#define TINYPY_HIR_REGALLOC 1
#endif

/* Canonical slots are conservatively observable by the existing native JIT.
 * Permit their reuse only in interpreter-only builds by default. */
#ifndef TINYPY_HIR_REUSE_CANONICAL
#define TINYPY_HIR_REUSE_CANONICAL (!TINYPY_ENABLE_JIT)
#endif

/* Late, transient register allocation for freshly lowered ordinary RegVM
 * code, before runtime caches/fusion metadata exist. Local slots and live
 * values crossing block boundaries are fixed. Unknown instructions or exhausted budgets leave the
 * original bytecode intact. Returns true only if the frame shrank. */
bool PyHirRegAlloc__compact(RegCode* code, const CodeObject* co);
