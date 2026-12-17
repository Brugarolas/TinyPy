#include "tinypy/compiler/hir.h"

#include <string.h>

typedef uint16_t HirValueId;

typedef enum HirValueKind {
    HIR_INPUT,
    HIR_LITERAL,
    HIR_TUPLE,
    HIR_LIST,
    HIR_PROJECT,
} HirValueKind;

typedef struct HirValue {
    HirValueKind kind;
    uint16_t source;
    uint16_t operand_base;
    uint16_t operand_count;
    HirValueId canonical;
} HirValue;

typedef struct HirRegion {
    HirValue values[PY_HIR_MAX_VALUES];
    HirValueId operands[PY_HIR_MAX_OPERANDS];
    HirValueId stack[PY_HIR_MAX_STACK];
    uint16_t value_count;
    uint16_t operand_count;
    uint16_t depth;
} HirRegion;

static bool add_value(HirRegion* r, HirValueKind kind, uint16_t source,
                      uint16_t base, uint16_t count, HirValueId* id) {
    if(r->value_count >= PY_HIR_MAX_VALUES) return false;
    *id = r->value_count++;
    r->values[*id] = (HirValue){kind, source, base, count, *id};
    return true;
}

static bool push(HirRegion* r, HirValueId id) {
    if(r->depth >= PY_HIR_MAX_STACK) return false;
    r->stack[r->depth++] = id;
    return true;
}

static bool build_aggregate(HirRegion* r, HirValueKind kind, uint16_t count) {
    if(count > 255u || count > r->depth ||
       count > PY_HIR_MAX_OPERANDS - r->operand_count) return false;
    const uint16_t start = (uint16_t)(r->depth - count);
    HirValueId id;
    if(!add_value(r, kind, 0, r->operand_count, count, &id)) return false;
    memcpy(r->operands + r->operand_count, r->stack + start,
           (size_t)count * sizeof(HirValueId));
    r->operand_count = (uint16_t)(r->operand_count + count);
    r->depth = start;
    return push(r, id);
}

static bool unpack_aggregate(HirRegion* r, uint16_t count) {
    if(r->depth == 0 || count > 255u) return false;
    const HirValueId source = r->stack[r->depth - 1];
    const HirValueId aggregate = r->values[source].canonical;
    const HirValue* value = &r->values[aggregate];
    if((value->kind != HIR_TUPLE && value->kind != HIR_LIST) ||
       value->operand_count != count) return false;
    if(count > PY_HIR_MAX_STACK - (r->depth - 1u) ||
       count > PY_HIR_MAX_VALUES - r->value_count) return false;
    --r->depth;
    /* Unpacking places the first component on top of the legacy stack. The
     * HIR projections themselves carry explicit aggregate and component IDs. */
    for(uint16_t i = count; i != 0; --i) {
        const uint16_t component = (uint16_t)(i - 1u);
        const HirValueId input = r->operands[value->operand_base + component];
        HirValueId id;
        if(!add_value(r, HIR_PROJECT, aggregate, component, 0, &id)) return false;
        r->values[id].canonical = r->values[input].canonical;
        if(!push(r, id)) return false;
    }
    return true;
}

static bool translate(HirRegion* r, const PyHirInstruction* inst, uint16_t pc) {
    HirValueId id;
    switch(inst->op) {
        case PY_HIR_LITERAL:
            return add_value(r, HIR_LITERAL, pc, 0, 0, &id) && push(r, id);
        case PY_HIR_TUPLE: return build_aggregate(r, HIR_TUPLE, inst->arg);
        case PY_HIR_LIST: return build_aggregate(r, HIR_LIST, inst->arg);
        case PY_HIR_UNPACK: return unpack_aggregate(r, inst->arg);
        case PY_HIR_DROP:
            if(r->depth == 0) return false;
            --r->depth;
            return true;
        case PY_HIR_DUP:
            if(r->depth == 0) return false;
            return push(r, r->stack[r->depth - 1]);
        case PY_HIR_DUP_TWO:
            if(r->depth < 2 || r->depth > PY_HIR_MAX_STACK - 2u) return false;
            id = r->stack[r->depth - 2];
            if(!push(r, id)) return false;
            return push(r, r->stack[r->depth - 2]);
        case PY_HIR_SWAP:
            if(r->depth < 2) return false;
            id = r->stack[r->depth - 1];
            r->stack[r->depth - 1] = r->stack[r->depth - 2];
            r->stack[r->depth - 2] = id;
            return true;
        case PY_HIR_ROTATE_THREE:
            if(r->depth < 3) return false;
            id = r->stack[r->depth - 1];
            r->stack[r->depth - 1] = r->stack[r->depth - 2];
            r->stack[r->depth - 2] = r->stack[r->depth - 3];
            r->stack[r->depth - 3] = id;
            return true;
        default: return false;
    }
}

bool PyHir__plan(const PyHirInstruction* instructions, size_t count,
                 uint16_t input_count, PyHirPlan* out) {
    if(out == NULL) return false;
    /* Only these fields are valid on failure; avoid clearing the output array. */
    out->output_count = 0;
    out->eliminated_allocations = 0;
    out->eliminated_literals = 0;
    if(instructions == NULL || count == 0 || count > PY_HIR_MAX_INSTRUCTIONS ||
       input_count > PY_HIR_MAX_STACK) return false;

    HirRegion r;
    r.value_count = 0;
    r.operand_count = 0;
    r.depth = 0;
    for(uint16_t i = 0; i < input_count; ++i) {
        HirValueId id;
        if(!add_value(&r, HIR_INPUT, i, 0, 0, &id) || !push(&r, id)) return false;
    }
    for(uint16_t i = 0; i < count; ++i)
        if(!translate(&r, &instructions[i], i)) return false;

    /* Escape analysis: the region's only observations are its live-outs.
     * After forwarding exact projections, a live aggregate would escape this
     * region and is deliberately rejected. All remaining aggregate definitions
     * are dead, even if they referenced other virtual aggregates. */
    bool live_literals[PY_HIR_MAX_INSTRUCTIONS] = {false};
    for(uint16_t i = 0; i < r.depth; ++i) {
        const HirValue* original = &r.values[r.stack[i]];
        const HirValue* value = &r.values[original->canonical];
        PyHirOutput output;
        output.index = value->source;
        output.snapshot = false;
        switch(value->kind) {
            case HIR_INPUT:
                output.kind = PY_HIR_OUTPUT_INPUT;
                output.snapshot = original->kind == HIR_PROJECT;
                break;
            case HIR_LITERAL:
                output.kind = PY_HIR_OUTPUT_LITERAL;
                live_literals[value->source] = true;
                break;
            default: return false;
        }
        out->outputs[i] = output;
    }
    uint16_t allocations = 0, literals = 0;
    for(uint16_t i = input_count; i < r.value_count; ++i) {
        const HirValue* value = &r.values[i];
        if(value->kind == HIR_TUPLE || value->kind == HIR_LIST) ++allocations;
        else if(value->kind == HIR_LITERAL && !live_literals[value->source]) ++literals;
    }
    out->output_count = r.depth;
    out->eliminated_allocations = allocations;
    out->eliminated_literals = literals;
    return true;
}
