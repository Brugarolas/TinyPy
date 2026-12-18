#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Regional optimization is optional and bounded. Unsupported regions are
 * left unoptimized. Structural SSA has its own independent limits. */
#ifndef TINYPY_ENABLE_HIR
#define TINYPY_ENABLE_HIR 1
#endif

/* Disable independently when diagnosing register-layout regressions. */
#ifndef TINYPY_HIR_COMPACT_FRAMES
#define TINYPY_HIR_COMPACT_FRAMES 1
#endif

/* Enable the direct SSA emitter independently. */
#ifndef TINYPY_HIR_DIRECT_LOWER
#define TINYPY_HIR_DIRECT_LOWER 1
#endif
#ifndef TINYPY_HIR_DIRECT_MAX_OPS
#define TINYPY_HIR_DIRECT_MAX_OPS 1048576
#endif
/* The normal optimized build uses SSA only. Keep an explicit diagnostic
 * escape hatch while the source-format and register-encoding limits remain. */
#ifndef TINYPY_HIR_REQUIRE_DIRECT
#if TINYPY_ENABLE_HIR && TINYPY_HIR_DIRECT_LOWER && (!defined(TINYPY_HIR_GLOBAL_SSA) || TINYPY_HIR_GLOBAL_SSA) && (!defined(TINYPY_HIR_OPTIMIZE) || TINYPY_HIR_OPTIMIZE)
#define TINYPY_HIR_REQUIRE_DIRECT 1
#else
#define TINYPY_HIR_REQUIRE_DIRECT 0
#endif
#endif
/* Structural limits are distinct from optimization budgets. IDs and operand
 * vector lengths must also fit the packed alias index and c11_vector. */
#if TINYPY_HIR_DIRECT_MAX_OPS < 1 || TINYPY_HIR_DIRECT_MAX_OPS > 1048576
#error "TINYPY_HIR_DIRECT_MAX_OPS must be in [1, 1048576]"
#endif
#define PY_HIR_STRUCT_MAX_VALUES ((uint32_t)TINYPY_HIR_DIRECT_MAX_OPS * 4u)
#define PY_HIR_STRUCT_MAX_OPERANDS ((uint32_t)TINYPY_HIR_DIRECT_MAX_OPS * 16u)
#if TINYPY_HIR_REQUIRE_DIRECT && (!TINYPY_ENABLE_HIR || !TINYPY_HIR_DIRECT_LOWER)
#error "TINYPY_HIR_REQUIRE_DIRECT requires the direct HIR emitter"
#endif
#ifndef TINYPY_HIR_DIRECT_DIAGNOSTICS
#define TINYPY_HIR_DIRECT_DIAGNOSTICS 0
#endif

#define PY_HIR_MAX_INSTRUCTIONS 32u
#define PY_HIR_MAX_VALUES 512u
#define PY_HIR_MAX_OPERANDS 512u
#define PY_HIR_MAX_STACK 256u

typedef enum PyHirOpcode {
    PY_HIR_LITERAL,
    PY_HIR_TUPLE,
    PY_HIR_LIST,
    PY_HIR_UNPACK,
    PY_HIR_DROP,
    PY_HIR_DUP,
    PY_HIR_DUP_TWO,
    PY_HIR_SWAP,
    PY_HIR_ROTATE_THREE,
} PyHirOpcode;

/* The legacy frontend adapter translates its instruction stream to these
 * operations. Literal payloads are opaque to the optimizer; the adapter
 * owns their lowering. An unpack is legal only on a fresh exact aggregate. */
typedef struct PyHirInstruction {
    PyHirOpcode op;
    uint16_t arg;
} PyHirInstruction;

typedef enum PyHirOutputKind {
    PY_HIR_OUTPUT_INPUT,
    PY_HIR_OUTPUT_LITERAL,
} PyHirOutputKind;

typedef struct PyHirOutput {
    /* Entry value index or instruction index, according to kind. */
    uint16_t index;
    PyHirOutputKind kind;
    /* A projected entry value is a snapshot, not an alias to a mutable local. */
    bool snapshot;
} PyHirOutput;

typedef struct PyHirPlan {
    uint16_t output_count;
    uint16_t eliminated_allocations;
    uint16_t eliminated_literals;
    PyHirOutput outputs[PY_HIR_MAX_STACK];
} PyHirPlan;

/* Build a region with explicit SSA value IDs, forward aggregate projections,
 * and eliminate dead definitions. Success means every live-out value can be
 * lowered as a scalar input or literal. No user-code calls, dynamic unpacking,
 * escaping aggregates or exception-producing transformations are supported.
 * On failure the output plan is empty and the caller must use the old path. */
bool PyHir__plan(const PyHirInstruction* instructions, size_t count,
                 uint16_t input_count, PyHirPlan* out);
