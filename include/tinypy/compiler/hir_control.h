#pragma once

#include "tinypy/compiler/hir_ssa.h"

/* The handler stack is persistent: state 0 is empty; other IDs identify a
 * BEGIN_TRY site and whether its exception has been taken out of flight.
 * Exceptional edges read explicitly named canonical frame slots. Suspension
 * exposes saved operand IDs and fresh edge definitions for resumed state. */
#define PY_HIR_CONTROL_UNSET UINT32_MAX

typedef struct PyHirControlOp {
    uint32_t state_before;
    uint32_t handler_state;
    int32_t handler_ip;    /* -1: unwind out of this body */
    int32_t handler_depth; /* canonical operand prefix at handler entry */
    int32_t resume_ip;     /* -1: no suspension; AWAIT resumes at itself */
    int32_t resume_depth;
    PyHirValueId exception_base, resume_base; /* implicit, disjoint edge definitions */
    uint32_t resume_operand_base; /* slice of the saved operand-ID vector */
} PyHirControlOp;

typedef struct PyHirControl {
    PyHirControlOp* ops;
    uint32_t* entry; /* handler state at each block entry */
    uint32_t* parent; /* indexed by BEGIN_TRY source IP */
    uint32_t* catching_parent;
    PyHirValueId* resume_operands;
    uint32_t resume_operand_count;
    uint32_t state_value_count; /* IDs immediately after ordinary SSA values */
    uint32_t payload_base; /* sparse implicit IDs: three slots per source IP */
} PyHirControl;

bool PyHirControl__build(PyHirControl* out, FrontendArena* arena, const PyHirSsa* s);
bool PyHirControl__verify(const PyHirControl* control, const PyHirSsa* s);

/* Each edge has a compact implicit parameter vector: local slots, operand
 * slots, then pending exception or (sent value, throwing flag). The IDs are
 * fresh at the edge, never aliases of optimistic normal-flow facts. Only
 * resume operands need a separate source-ID vector; exceptional operands
 * are reads from the canonical register prefix preserved by BEGIN_TRY. */
typedef enum PyHirStateKind {
    PY_HIR_STATE_LOCAL = 1,
    PY_HIR_STATE_CANONICAL,
    PY_HIR_STATE_SAVED_OPERAND,
    PY_HIR_STATE_EXCEPTION,
    PY_HIR_STATE_SENT,
    PY_HIR_STATE_THROWING,
} PyHirStateKind;

typedef struct PyHirStateValue {
    PyHirValueId id;
    PyHirValueId saved_operand; /* normal SSA source, only for SAVED_OPERAND */
    PyHirValueId target_operand; /* block argument or continuation operand */
    uint32_t target_local; /* frame-version parameter or opaque reload */
    int32_t target_ip; /* destination program point */
    PyHirValueId canonical_origin; /* initial BEGIN_TRY copy, not a current-value fact */
    PyHirValueId target_payload; /* implicit exception/sent/throwing parameter */
    uint16_t slot; /* local/operand index; UINT16_MAX for VM payloads */
    uint8_t kind;
} PyHirStateValue;

uint32_t PyHirControl__edge_count(const PyHirControl* c, const PyHirSsa* s,
                                 int32_t ip, bool resume);
bool PyHirControl__edge_value(const PyHirControl* c, const PyHirSsa* s,
                             int32_t ip, bool resume, uint32_t index, PyHirStateValue* out);

/* VM payload parameters are separate from ordinary SSA operands. Each
 * handler merges incoming exceptions at its BEGIN_TRY site. Each suspension
 * site has sent/throwing parameters (initial AWAIT input is None/false).
 * These IDs are sparse and require no per-operation payload table. */
typedef struct PyHirPayloadInputs {
    PyHirValueId exception, sent, throwing;
} PyHirPayloadInputs;

bool PyHirControl__payload_inputs(const PyHirControl* c,const PyHirSsa* s,
                                int32_t ip,PyHirPayloadInputs* out);
