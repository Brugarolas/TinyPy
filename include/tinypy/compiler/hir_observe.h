#pragma once

#include "tinypy/compiler/hir_ssa.h"
#include "tinypy/compiler/hir_source.h"

/* Conservative frame effects, independent of optimistic SCCP facts. A
 * potential observer may inspect every local, including unbound slots.
 * Masks describe explicit local accesses only; flags cover all slots. */
typedef enum PyHirObservation {
    PY_HIR_OBSERVE_TRACE = 1u << 0,
    PY_HIR_OBSERVE_CALLBACK = 1u << 1,
    PY_HIR_OBSERVE_GC = 1u << 2,
    PY_HIR_OBSERVE_EXCEPTION = 1u << 3,
    PY_HIR_OBSERVE_SUSPEND = 1u << 4,
    PY_HIR_OBSERVE_FRAME = 1u << 5,
    PY_HIR_OBSERVE_WATCHDOG = 1u << 6,
    PY_HIR_OBSERVE_RETURN = 1u << 7,
} PyHirObservation;

typedef struct PyHirFrameEffect {
    uint16_t flags;
    int32_t read_slot, write_slot; /* -1: no explicit access */
    bool may_clobber_after;
} PyHirFrameEffect;

static inline bool PyHirObserve__after_clobber(Opcode opcode) {
    if(opcode == OP_LOAD_FAST || opcode == OP_STORE_FAST || opcode == OP_DELETE_FAST) return false;
    return (PyHirSsa__effects(opcode) & (PY_HIR_EFFECT_CALL | PY_HIR_EFFECT_ALLOCATE |
             PY_HIR_EFFECT_WRITE_FRAME | PY_HIR_EFFECT_SUSPEND)) != 0;
}

static inline PyHirFrameEffect PyHirObserve__at(const PyHirSsa* s, int32_t ip) {
    PyHirFrameEffect f = {.read_slot=-1,.write_slot=-1};
    if(!s || !s->cfg || !s->cfg->source || !s->ops || ip<0 || ip>=s->cfg->source->source_words.length || !s->ops[ip].present) return f;
    const PyHirCfg* cfg=s->cfg;
    const CodeObject* co=cfg->source;
    PyHirSourceHeader h=PyHirSource__header(co,ip);
    Opcode op=(Opcode)h.opcode;
    uint16_t effects=PyHirSsa__effects(op);
    /* A block entry may be reached from a different line or activation.
     * Missing locations are not evidence that a trace event is impossible. */
    if(ip==0 || cfg->leader[ip] || !co->source_locations.data ||
       !PyHirSource__same_location(co,ip-1,ip)) f.flags|=PY_HIR_OBSERVE_TRACE;
    if(effects&PY_HIR_EFFECT_CALL) f.flags|=PY_HIR_OBSERVE_CALLBACK;
    if(effects&PY_HIR_EFFECT_ALLOCATE) f.flags|=PY_HIR_OBSERVE_GC;
    if(effects&PY_HIR_EFFECT_RAISE) f.flags|=PY_HIR_OBSERVE_EXCEPTION;
    if(effects&PY_HIR_EFFECT_SUSPEND) f.flags|=PY_HIR_OBSERVE_SUSPEND;
    if(op==OP_RETURN_VALUE) f.flags|=PY_HIR_OBSERVE_RETURN;
    if(op==OP_LOAD_FAST || op==OP_DELETE_FAST) f.read_slot=h.immediate;
    if(op==OP_STORE_FAST || op==OP_DELETE_FAST) f.write_slot=h.immediate;
    if(op==OP_LOAD_SELF_ATTR || op==OP_STORE_SELF_ATTR) f.read_slot=0;
    if((effects&(PY_HIR_EFFECT_READ_FRAME|PY_HIR_EFFECT_WRITE_FRAME)) &&
       op!=OP_LOAD_FAST && op!=OP_STORE_FAST && op!=OP_DELETE_FAST) f.flags|=PY_HIR_OBSERVE_FRAME;
#if TINYPY_ENABLE_WATCHDOG
    f.flags|=PY_HIR_OBSERVE_WATCHDOG;
#endif
    f.may_clobber_after=PyHirObserve__after_clobber(op);
    return f;
}
