#pragma once

#include "tinypy/compiler/hir_ssa.h"

#ifndef TINYPY_HIR_LOCAL_SSA
#define TINYPY_HIR_LOCAL_SSA 1
#endif

/* Frame-version SSA. An opaque version denotes the value currently stored in
 * a real frame slot, not an immutable scalar. Stores remain observable. */
typedef enum PyHirLocalKind {
    PY_HIR_LOCAL_PARAMETER = 1,
    PY_HIR_LOCAL_STORE,
    PY_HIR_LOCAL_UNBOUND,
    PY_HIR_LOCAL_OPAQUE,
} PyHirLocalKind;

/* A version encodes (definition index, slot). Frame-wide clobbers and
 * block parameters share one descriptor, not one allocation per local. */
#define PY_HIR_LOCAL_SLOT_BITS 6u
#define PY_HIR_LOCAL_SLOT_MASK 63u
#define PY_HIR_LOCAL_ALL_SLOTS UINT16_MAX

typedef struct PyHirLocalDef {
    PyHirValueId operand; /* operand SSA value for STORE, zero otherwise */
    int32_t source_ip;
    uint16_t slot;
    uint8_t kind;
} PyHirLocalDef;

typedef struct PyHirLocalOp {
    uint32_t before, after; /* contiguous versions for an opaque frame clobber */
    uint32_t read, write;
} PyHirLocalOp;

typedef struct PyHirLocalBlock {
    uint32_t parameter_base;
    uint32_t argument_base[2];
} PyHirLocalBlock;

typedef struct PyHirLocals {
    PyHirLocalDef* defs; /* one-based descriptors, indexed by version >> 6 */
    PyHirLocalOp* ops;
    PyHirLocalBlock* blocks;
    uint32_t* arguments;
    uint32_t def_count, argument_count;
    uint16_t slots;
} PyHirLocals;

static inline const PyHirLocalDef* PyHirLocals__definition(const PyHirLocals* l, uint32_t version) {
    uint32_t index = version >> PY_HIR_LOCAL_SLOT_BITS;
    unsigned slot = version & PY_HIR_LOCAL_SLOT_MASK;
    if(!l || !index || index > l->def_count || slot >= l->slots) return NULL;
    const PyHirLocalDef* d = &l->defs[index];
    return d->slot == PY_HIR_LOCAL_ALL_SLOTS || d->slot == slot ? d : NULL;
}

bool PyHirLocals__build(PyHirLocals* out, FrontendArena* arena, const PyHirSsa* s);
bool PyHirLocals__verify(const PyHirLocals* locals, const PyHirSsa* s);
/* Return a literal RHS source IP for an immediately consumed local read.
 * No inference crosses a line event, callback, local overwrite or block. */
int32_t PyHirLocals__literal_source(const PyHirSsa* s, int32_t ip);
