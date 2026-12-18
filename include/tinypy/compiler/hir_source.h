#pragma once

#include "tinypy/objects/codeobject.h"

/* Source operation IDs are stable. Control targets are absolute IDs;
 * source locations are independent of the executable register bytecode. */
typedef struct PyHirSourceOp {
    uint16_t opcode, immediate;
    int32_t target; /* -1 until resolved, or for non-branch operations */
    int32_t line, region;
} PyHirSourceOp;

/* Packed words use an 8-bit opcode and a 24-bit payload. Branch payloads
 * are absolute source IDs; non-branch payloads retain the 16-bit immediate.
 * Bytecode is only a compatibility value returned to transitional consumers. */
static inline bool PyHirSource__is_branch(Opcode op) {
    return (op >= OP_JUMP_FORWARD && op <= OP_LOOP_BREAK) ||
           op == OP_FOR_ITER || op == OP_FOR_ITER_YIELD_VALUE || op == OP_END_ASYNC_FOR ||
           op == OP_GUARD_RANGE_LOOP || op == OP_GUARD_NUMERIC_LOCAL || op == OP_GUARD_RESUME ||
           op == OP_GUARD_TUPLE_LOCAL || op == OP_GUARD_CTOR;
}

/* Semantic source header, independent of the legacy relative-jump pair.
 * Like word(), the caller must supply a valid source index. The checked
 * public get() additionally validates opcode/payload and source locations. */
typedef struct PyHirSourceHeader {
    uint16_t opcode, immediate;
    int32_t target;
} PyHirSourceHeader;

static inline PyHirSourceHeader PyHirSource__header(const CodeObject* co, int32_t ip) {
    if(!co->source_packed) {
        Bytecode legacy = c11__getitem(Bytecode, &co->source_words, ip);
        bool branch = PyHirSource__is_branch((Opcode)legacy.op);
        /* Legacy fixtures use signed relative displacements. */
        int64_t target = (int64_t)ip + (int16_t)legacy.arg;
        return (PyHirSourceHeader){legacy.op, branch ? 0 : legacy.arg,
                                   branch && target >= INT32_MIN && target <= INT32_MAX ? (int32_t)target : -1};
    }
    uint32_t word = c11__getitem(uint32_t, &co->source_words, ip);
    uint16_t op = (uint16_t)(word & UINT32_C(255));
    uint32_t payload = word >> 8;
    /* A numeric local guard (lowering views only) packs its slot above a
     * 16-bit target: PY_HIR_GUARD_PAYLOAD. */
    if(op == OP_GUARD_NUMERIC_LOCAL)
        return (PyHirSourceHeader){op, (uint16_t)(payload >> 16), (int32_t)(payload & UINT32_C(0xffff))};
    /* A tuple local guard: slot | (width - 1) << 8 above an 11-bit target
     * (versioned views stay below 2048 operations): PY_HIR_TUPLE_GUARD_PAYLOAD. */
    if(op == OP_GUARD_TUPLE_LOCAL || op == OP_GUARD_CTOR) /* a constructor guard: its class id */
        return (PyHirSourceHeader){op, (uint16_t)(payload >> 11), (int32_t)(payload & UINT32_C(0x7ff))};
    bool branch = PyHirSource__is_branch((Opcode)op);
    return (PyHirSourceHeader){op, branch ? 0 : (uint16_t)payload, branch ? (int32_t)payload : -1};
}
#define PY_HIR_GUARD_PAYLOAD(target, slot) ((uint32_t)(target) | ((uint32_t)(slot) << 16))
#define PY_HIR_TUPLE_GUARD_PAYLOAD(target, immediate) ((uint32_t)(target) | ((uint32_t)(immediate) << 11))

static inline Bytecode PyHirSource__word(const CodeObject* co, int32_t ip) {
    if(!co->source_packed) return c11__getitem(Bytecode, &co->source_words, ip);
    uint32_t word = c11__getitem(uint32_t, &co->source_words, ip);
    Opcode op = (Opcode)(word & UINT32_C(255));
    uint32_t payload = word >> 8;
    return (Bytecode){(uint16_t)op, (uint16_t)(PyHirSource__is_branch(op) ?
                       (int64_t)payload - ip : payload)};
}

/* The compound literal has automatic storage for the enclosing block. */
#define PY_HIR_WORD_PTR(co, ip) (&((Bytecode[]){PyHirSource__word((co), (ip))})[0])

typedef struct PyHirLocationRun {
    int32_t start;
    BytecodeEx location;
} PyHirLocationRun;

BytecodeEx PyHirSource__location(const CodeObject* co, int32_t ip);
static inline bool PyHirSource__same_location(const CodeObject* co, int32_t a, int32_t b) {
    BytecodeEx x = PyHirSource__location(co, a), y = PyHirSource__location(co, b);
    return x.lineno == y.lineno && x.iblock == y.iblock;
}

typedef bool (*PyHirSourceReader)(const void* ctx, int32_t ip, PyHirSourceOp* out);
/* Validate the whole stream before replacing storage. The reader must be
 * deterministic and must not mutate the CodeObject. */
bool PyHirSource__publish(CodeObject* co, int32_t count, PyHirSourceReader read, const void* ctx);

/* Shared source-operation view. */
int32_t PyHirSource__count(const CodeObject* co);
bool PyHirSource__decode(PyHirSourceOp* out, Bytecode code, BytecodeEx ex,
                         int32_t ip, int32_t count);
bool PyHirSource__encode(const PyHirSourceOp* op, int32_t ip, int32_t count,
                         Bytecode* code, BytecodeEx* ex);
bool PyHirSource__get(const CodeObject* co, int32_t ip, PyHirSourceOp* out);

/* Verify that an entire resolved source stream has the same stable IDs and
 * metadata as its compatibility storage. No allocations are required. */
bool PyHirSource__matches(const CodeObject* co, const PyHirSourceOp* source, int32_t count);
