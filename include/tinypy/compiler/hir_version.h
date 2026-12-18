#pragma once

#include "tinypy/compiler/hir.h"
#include "tinypy/compiler/hir_cfg.h"

/*
 * Range loop versioning (interpreter builds). A `for x in range(...)` loop is
 * duplicated in the source stream lowered for a function: a fast copy entered
 * through OP_GUARD_RANGE_LOOP and the original loop as its generic copy. The
 * guard runs once per entry (no per-iteration cost): it passes only for a
 * builtin range iterator in a frame that never ran slow (traced). That lets
 * SCCP know the induction value is an int and keep local facts across lines
 * until a call (hir_sccp.inc). The persistent CodeObject is never modified;
 * lowering reads a transient view and maps the register code back to the
 * original source IDs.
 */
#ifndef TINYPY_HIR_RANGE_VERSIONING
#define TINYPY_HIR_RANGE_VERSIONING (TINYPY_ENABLE_HIR && !TINYPY_ENABLE_JIT && !TINYPY_ENABLE_WATCHDOG)
#endif

typedef struct PyHirVersioned {
    CodeObject view;   /* shallow copy of the source CodeObject, versioned source */
    int32_t* origin;   /* view source ID -> original source ID */
    int32_t count;     /* view source operations */
    FrontendArena arena;
} PyHirVersioned;

/* False (and nothing to destroy) when no loop is worth versioning. */
bool PyHirVersion__build(PyHirVersioned* out, const CodeObject* co);
void PyHirVersion__destroy(PyHirVersioned* v);
