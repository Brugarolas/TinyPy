#include "tinypy/compiler/hir_ssa.h"
#include "tinypy/compiler/hir.h"
#include "tinypy/compiler/hir_source.h"
#include "tinypy/compiler/arena.h"
#include "tinypy/compiler/hir_locals.h"
#include "tinypy/compiler/hir_control.h"
#include "tinypy/compiler/hir_class.h"

/* Bound structural memory independently of the optimizer. The same limits
 * apply to parser seeds, normal construction and independent verification. */
#define SSA_MAX_OPS ((unsigned)TINYPY_HIR_DIRECT_MAX_OPS)
#define SSA_MAX_VALUES PY_HIR_STRUCT_MAX_VALUES
#define SSA_MAX_OPERANDS PY_HIR_STRUCT_MAX_OPERANDS
/* Keep optional analyses at their previous budgets. Structural lowering
 * of large bodies does not require facts or local version tables. */
#define SSA_OPT_MAX_OPS PY_HIR_OPT_MAX_OPS
#define SSA_OPT_MAX_VALUES 32768u
#define SSA_OPT_MAX_OPERANDS 65536u
#define SSA_MAX_STACK PY_HIR_OPT_MAX_STACK
#define SSA_MAX_ROUNDS 16u
_Static_assert(SSA_MAX_VALUES <= UINT32_C(0x7fffff), "handler snapshots must fit compact SSA edges");
#define DYNAMIC_EFFECTS (PY_HIR_EFFECT_RAISE | PY_HIR_EFFECT_ALLOCATE | PY_HIR_EFFECT_READ_HEAP | \
                         PY_HIR_EFFECT_WRITE_HEAP | PY_HIR_EFFECT_READ_FRAME | PY_HIR_EFFECT_WRITE_FRAME | \
                         PY_HIR_EFFECT_CALL)

uint16_t PyHirSsa__effects(Opcode op) {
    switch(op) {
        case OP_NO_OP: case OP_CAPTURE_NAME: case OP_CAPTURE_SCOPE:
        case OP_POP_TOP: case OP_DUP_TOP: case OP_DUP_TOP_TWO:
        case OP_ROT_TWO: case OP_ROT_THREE: case OP_LOAD_CONST: case OP_LOAD_SMALL_INT:
        case OP_LOAD_NONE: case OP_LOAD_TRUE: case OP_LOAD_FALSE: case OP_LOAD_ELLIPSIS:
        case OP_LOAD_NULL: case OP_LOAD_NAME_AS_INT: case OP_IS_OP: return 0;
        case OP_LOAD_FAST: return PY_HIR_EFFECT_READ_FRAME | PY_HIR_EFFECT_RAISE;
        case OP_SAVE_RETURN: return PY_HIR_EFFECT_READ_FRAME;
        case OP_MAKE_CELL: case OP_LOAD_DEREF: case OP_STORE_DEREF: case OP_DELETE_DEREF:
        case OP_STORE_CLOSURE:
            return DYNAMIC_EFFECTS;
        case OP_STORE_FAST: return PY_HIR_EFFECT_WRITE_FRAME;
        case OP_DELETE_FAST: return PY_HIR_EFFECT_WRITE_FRAME | PY_HIR_EFFECT_RAISE;
        case OP_BUILD_TUPLE: case OP_BUILD_LIST:
            return PY_HIR_EFFECT_ALLOCATE | PY_HIR_EFFECT_RAISE | PY_HIR_EFFECT_READ_HEAP | PY_HIR_EFFECT_WRITE_HEAP;
        case OP_JUMP_FORWARD: case OP_LOOP_BREAK: case OP_LOOP_CONTINUE: case OP_RETURN_VALUE:
        case OP_GUARD_RANGE_LOOP: case OP_GUARD_NUMERIC_LOCAL: case OP_GUARD_RESUME:
        case OP_GUARD_TUPLE_LOCAL: case OP_GUARD_CTOR:
            return PY_HIR_EFFECT_CONTROL;
        case OP_POP_JUMP_IF_FALSE: case OP_POP_JUMP_IF_TRUE: case OP_JUMP_IF_TRUE_OR_POP:
        case OP_JUMP_IF_FALSE_OR_POP: case OP_SHORTCUT_IF_FALSE_OR_POP: case OP_POP_JUMP_IF_NOT_MATCH:
        case OP_FOR_ITER: case OP_RAISE: case OP_RAISE_ASSERT: case OP_RE_RAISE: case OP_RAISE_CURRENT:
        case OP_BEGIN_TRY: case OP_END_TRY: case OP_HANDLE_EXCEPTION:
            return DYNAMIC_EFFECTS | PY_HIR_EFFECT_CONTROL;
        case OP_AWAIT: case OP_YIELD_FROM: case OP_YIELD_VALUE: case OP_YIELD_RESUME:
        case OP_GET_AWAITABLE: case OP_GET_AITER: case OP_GET_ANEXT: case OP_END_ASYNC_FOR:
        case OP_ASYNC_WITH_ENTER: case OP_ASYNC_WITH_EXIT: case OP_FOR_ITER_YIELD_VALUE:
            return DYNAMIC_EFFECTS | PY_HIR_EFFECT_CONTROL | PY_HIR_EFFECT_SUSPEND;
        default: return DYNAMIC_EFFECTS;
    }
}

bool PyHirSsa__has_opaque_control(const PyHirCfg* cfg) {
    if(cfg->has_handlers) return true;
    /* Decided by the CFG builder while it visited the reachable operations. */
    if(cfg->opaque_control) return cfg->opaque_control == 2;
    for(int32_t ip=0; ip<cfg->source->source_words.length; ++ip) {
        if(cfg->depth[ip]==PY_HIR_DEPTH_UNKNOWN) continue;
        if(PyHirCfg__opaque_opcode((Opcode)PyHirSource__header(cfg->source, ip).opcode)) return true;
    }
    return false;
}

/* For ordinary operations, inputs are the required suffix of the operand
 * vector. keep is the prefix of that suffix that survives unchanged. */
static bool contract(Opcode op, const PyHirFlow* f, unsigned* keep, unsigned* results) {
    *keep = 0;
    if(f->required_depth < 0 || f->required_depth > (int)SSA_MAX_STACK) return false;
    switch(op) {
        case OP_BEGIN_TRY: *keep=(unsigned)f->required_depth; break;
        case OP_WITH_ENTER: case OP_GET_ANEXT: *keep=1; break;
        case OP_ASYNC_WITH_EXIT:
            if(f->required_depth==3) { *results=1; return true; }
            break;
        case OP_FOR_ITER_YIELD_VALUE: return false;
        case OP_LIST_APPEND: case OP_SET_ADD: *keep = 2; break;
        case OP_DICT_ADD: *keep = 2; break;
        case OP_FOR_ITER: *keep = 1; break;
        /* Chained comparison: the taken edge produces False; fallthrough
         * keeps the middle operand. Handled separately. */
        case OP_SHORTCUT_IF_FALSE_OR_POP: *results = 1; return true;
        case OP_DUP_TOP: case OP_DUP_TOP_TWO: case OP_ROT_TWO: case OP_ROT_THREE:
            *results = 0; return true;
        default: break;
    }
    int n = f->required_depth + (f->has_fallthrough ? f->fall_effect :
                               f->has_branch ? f->branch_effect : f->fall_effect) - (int)*keep;
    if(n < 0 || n > (int)SSA_MAX_STACK) return false;
    *results = (unsigned)n;
    return true;
}

/* These source events only rearrange the builder's value cursor. They
 * have no runtime SSA operands or results. Keep their stable source IDs. */
static bool cursor_only(Opcode op) {
    switch(op) {
        case OP_POP_TOP: case OP_DUP_TOP: case OP_DUP_TOP_TWO:
        case OP_ROT_TWO: case OP_ROT_THREE: return true;
        default: return false;
    }
}

static bool append_ids(FrontendArena* arena, c11_vector* ids, const PyHirValueId* src,
                       unsigned count, uint32_t* base) {
    if(count > SSA_MAX_OPERANDS - (unsigned)ids->length) return false;
    *base = (uint32_t)ids->length;
    if(count) {
        unsigned want = (unsigned)ids->length + count;
        if(want > (unsigned)ids->capacity) {
            unsigned capacity = (unsigned)ids->capacity * 2u;
            if(capacity < 16) capacity = 16;
            if(capacity < want) capacity = want;
            if(capacity > SSA_MAX_OPERANDS) capacity = SSA_MAX_OPERANDS;
            void* data = FrontendArena__realloc(arena, ids->data,
                (size_t)ids->capacity * sizeof(*src),
                (size_t)ids->length * sizeof(*src), (size_t)capacity * sizeof(*src));
            if(!data) return false;
            ids->data = data;
            ids->capacity = (int)capacity;
        }
        memcpy((PyHirValueId*)ids->data + ids->length, src, count * sizeof(*src));
        ids->length += (int)count;
    }
    return true;
}

static bool allocate_ids(PyHirSsa* s, unsigned count, PyHirValueId* base) {
    if(count > SSA_MAX_VALUES - s->value_count) return false;
    *base = count ? s->value_count + 1u : 0;
    s->value_count += count;
    return true;
}

/* Reconstruct the outgoing operand vector, including edge-dependent values.
 * No SSA result is defined for stack shuffles: they only rename operands. */
static bool transfer(Opcode op, const PyHirFlow* f, const PyHirSsaOp* node,
                     PyHirValueId* stack, unsigned depth, unsigned keep, bool branch,
                     unsigned capacity, unsigned* out_depth) {
    unsigned req = (unsigned)f->required_depth, start = depth - req;
    int effect = branch ? f->branch_effect : f->fall_effect;
    int next = (int)depth + effect;
    if(next < 0 || (unsigned)next > capacity) return false;
    switch(op) {
        case OP_DUP_TOP: stack[depth] = stack[depth - 1]; break;
        case OP_DUP_TOP_TWO: stack[depth] = stack[depth - 2]; stack[depth+1] = stack[depth-1]; break;
        case OP_ROT_TWO: { PyHirValueId t = stack[depth-1]; stack[depth-1] = stack[depth-2]; stack[depth-2] = t; break; }
        case OP_ROT_THREE: { PyHirValueId t = stack[depth-1]; stack[depth-1] = stack[depth-2]; stack[depth-2] = stack[depth-3]; stack[depth-3] = t; break; }
        case OP_SHORTCUT_IF_FALSE_OR_POP:
            /* The taken edge writes a fresh False, not the comparison result. */
            if(branch) stack[start] = node->result_base;
            break;
        case OP_JUMP_IF_TRUE_OR_POP: case OP_JUMP_IF_FALSE_OR_POP: case OP_BEGIN_TRY: break;
        case OP_ASYNC_WITH_EXIT:
            if(req==3) {
                stack[start]=stack[depth-1]; stack[start+1]=node->result_base;
            } else stack[start]=node->result_base;
            break;
        case OP_FOR_ITER:
            if(!branch) stack[depth] = node->result_base;
            break;
        case OP_GUARD_RANGE_LOOP:
            /* Only the fallthrough proves the iterator is a range iterator. */
            if(!branch) stack[depth - 1] = node->result_base;
            break;
        default:
            if((unsigned)next != start + keep + node->result_count) return false;
            for(unsigned i = 0; i < node->result_count; ++i) stack[start + keep + i] = node->result_base + i;
            break;
    }
    *out_depth = (unsigned)next;
    return true;
}

uint8_t PyHirSsa__ctor_site(const PyHirSsa* s, int32_t ip, int32_t* callee) {
    const PyHirCfg* cfg = s->cfg;
    const PyHirSsaOp* call = &s->ops[ip];
    if(!call->present || call->opcode != OP_CALL || (call->arg >> 8) || call->result_count != 1 ||
       call->operand_count != 2u + call->arg) return 0;
    const PyHirValueId cls = s->operands[call->operand_base], nil = s->operands[call->operand_base + 1u];
    /* The callee's load starts the CALL's block, right after the guard. */
    for(int32_t j = ip - 1; j >= 2; --j) {
        const PyHirSsaOp* op = &s->ops[j];
        if(!op->present) return 0;
        if(op->result_count == 1 && op->result_base == cls) {
            const PyHirSsaOp* guard = &s->ops[j - 1];
            const PyHirSsaOp* copy = &s->ops[j - 2];
            if((op->opcode != OP_LOAD_GLOBAL && op->opcode != OP_LOAD_NONLOCAL) || !cfg->leader[j] ||
               j + 1 >= ip || s->ops[j + 1].opcode != OP_LOAD_NULL || s->ops[j + 1].result_count != 1 ||
               s->ops[j + 1].result_base != nil || !guard->present || guard->opcode != OP_GUARD_CTOR ||
               !PY_HIR_CTOR_ID(guard->arg) || (guard->arg & PY_HIR_CTOR_ENTRY) || guard->operand_count != 1 ||
               !copy->present || copy->opcode != op->opcode ||
               copy->arg != op->arg || copy->result_count != 1 ||
               s->operands[guard->operand_base] != copy->result_base) return 0;
            *callee = j;
            return PY_HIR_CTOR_ID(guard->arg);
        }
        if(cfg->leader[j]) return 0;
    }
    return 0;
}

bool PyHirSsa__advance(const PyHirSsa* s, int32_t ip, PyHirValueId* stack, unsigned* depth) {
    PyHirFlow flow;
    unsigned keep, results, next;

    if(ip < 0 || ip >= s->cfg->source->source_words.length || *depth > SSA_MAX_STACK ||
       !PyHirCfg__op_flow(s->cfg,ip,&flow) || !flow.has_fallthrough ||
       flow.has_branch || !contract((Opcode)PyHirSource__header(s->cfg->source, ip).opcode,&flow,&keep,&results) ||
       *depth < (unsigned)flow.required_depth || results != s->ops[ip].result_count ||
       !transfer((Opcode)PyHirSource__header(s->cfg->source, ip).opcode,&flow,&s->ops[ip],stack,*depth,keep,false,SSA_MAX_STACK,&next)) return false;
    *depth=next;
    return true;
}

static uint16_t type_set(py_Type type) {
    switch(type) {
        case tp_NoneType: return PY_HIR_T_NONE;
        case tp_bool: return PY_HIR_T_BOOL;
        case tp_int: return PY_HIR_T_INT;
        case tp_float: return PY_HIR_T_FLOAT;
        case tp_str: return PY_HIR_T_STR;
        case tp_bytes: return PY_HIR_T_BYTES;
        case tp_list: return PY_HIR_T_LIST;
        case tp_tuple: return PY_HIR_T_TUPLE;
        case tp_dict: return PY_HIR_T_DICT;
        case tp_slice: return PY_HIR_T_SLICE;
        case tp_function: return PY_HIR_T_FUNCTION;
        default: return 0;
    }
}
static PyHirFact exact(py_Type type, PyHirTruth truth) {
    return (PyHirFact){.type = type, .types = type_set(type), .exact = 1,
                       .truth = (uint8_t)truth, .defined = 1};
}
static PyHirFact integer_fact(int64_t value) {
    PyHirFact f = exact(tp_int, value ? PY_HIR_TRUTH_TRUE : PY_HIR_TRUTH_FALSE);
    f.integer = value;
    f.integer_known = 1;
    return f;
}
static bool fast_truth(PyHirFact f) {
    return f.types && !(f.types & ~PY_HIR_T_FAST_TRUTH);
}
static PyHirFact literal_fact(const CodeObject* co, Bytecode bc) {
    switch(bc.op) {
        case OP_LOAD_NONE: return exact(tp_NoneType, PY_HIR_TRUTH_FALSE);
        case OP_LOAD_TRUE: return exact(tp_bool, PY_HIR_TRUTH_TRUE);
        case OP_LOAD_FALSE: return exact(tp_bool, PY_HIR_TRUTH_FALSE);
        case OP_LOAD_SMALL_INT: return integer_fact((int16_t)bc.arg);
        case OP_LOAD_NAME_AS_INT: return exact(tp_int, PY_HIR_TRUTH_UNKNOWN);
        case OP_LOAD_NULL: return exact(tp_nil, PY_HIR_TRUTH_UNKNOWN);
        case OP_LOAD_ELLIPSIS: return exact(tp_ellipsis, PY_HIR_TRUTH_UNKNOWN);
        case OP_LOAD_FUNCTION: return exact(tp_function, PY_HIR_TRUTH_UNKNOWN);
        case OP_BUILD_BYTES: return exact(tp_bytes, PY_HIR_TRUTH_UNKNOWN);
        case OP_BUILD_STRING: return exact(tp_str, PY_HIR_TRUTH_UNKNOWN);
        case OP_LOAD_CONST: {
            if(bc.arg >= co->consts.length || !co->consts.data) break;
            const py_TValue* v = c11__at(py_TValue, &co->consts, bc.arg);
            switch(v->type) {
                case tp_NoneType: return exact(tp_NoneType, PY_HIR_TRUTH_FALSE);
                case tp_bool: return exact(tp_bool, v->_bool ? PY_HIR_TRUTH_TRUE : PY_HIR_TRUTH_FALSE);
                case tp_int: return integer_fact(v->_i64);
                case tp_float: return exact(tp_float, v->_f64 != 0.0 ? PY_HIR_TRUTH_TRUE : PY_HIR_TRUTH_FALSE);
                default: return exact(v->type, PY_HIR_TRUTH_UNKNOWN);
            }
        }
        case OP_BUILD_TUPLE: return exact(tp_tuple, PY_HIR_TRUTH_UNKNOWN);
        case OP_BUILD_LIST: return exact(tp_list, PY_HIR_TRUTH_UNKNOWN);
        case OP_BUILD_DICT: return exact(tp_dict, PY_HIR_TRUTH_UNKNOWN);
        case OP_BUILD_SLICE: return exact(tp_slice, PY_HIR_TRUTH_UNKNOWN);
        case OP_CONTAINS_OP:
        case OP_IS_OP: return exact(tp_bool, PY_HIR_TRUTH_UNKNOWN);
        case OP_SHORTCUT_IF_FALSE_OR_POP: return exact(tp_bool, PY_HIR_TRUTH_FALSE);
        default: break;
    }
    return (PyHirFact){0};
}

static bool equal_fact(PyHirFact a, PyHirFact b) {
    return a.exact == b.exact && (!a.exact || a.type == b.type) && a.truth == b.truth && a.types == b.types &&
           a.defined == b.defined && a.integer_known == b.integer_known &&
           (!a.integer_known || a.integer == b.integer);
}
static PyHirFact join(PyHirFact a, PyHirFact b) {
    if(!a.exact || !b.exact || a.type != b.type) { a.exact = 0; a.type = 0; }
    a.types = a.types && b.types ? a.types | b.types : 0;
    if(a.truth != b.truth) a.truth = PY_HIR_TRUTH_UNKNOWN;
    if(!b.integer_known || a.integer != b.integer) { a.integer_known = 0; a.integer = 0; }
    return a;
}

/* Start at TOP (unknown) and refine synchronously through incoming block
 * arguments. This deliberately sacrifices some loop facts instead of using
 * optimistic bottom values that could justify invalid transformations. */
static void infer(PyHirSsa* s, FrontendArena* arena) {
    const PyHirCfg* cfg = s->cfg;

    /* Parameter IDs form a contiguous prefix of the structural graph. */
    size_t parameters = 0;
    for(int32_t b = 0; b < cfg->block_count; ++b) parameters += (size_t)cfg->blocks[b].parameter_count;
    PyHirFact inline_merged[32];
    uint8_t inline_seen[32];
    PyHirFact* merged = parameters < 32 ? inline_merged :
        FrontendArena__alloc(arena, (parameters+1)*sizeof(*merged));
    uint8_t* seen = parameters < 32 ? inline_seen : FrontendArena__alloc(arena, parameters+1);
    if(!merged || !seen) return;
    for(int32_t ip = 0; ip < cfg->source->source_words.length; ++ip) {
        PyHirSsaOp* op = &s->ops[ip];
        if(op->present && op->result_count == 1) PyHirSsa__set_fact(s, op->result_base, literal_fact(cfg->source, (Bytecode){op->opcode,op->arg}));
    }
    for(unsigned round = 0; round < SSA_MAX_ROUNDS; ++round) {
        bool changed = false;
        memset(seen, 0, parameters+1);
        for(int32_t b = 0; b < cfg->block_count; ++b) {
            const PyHirBlock* block = &cfg->blocks[b];
            for(int32_t ip = block->start; ip < block->end; ++ip) {
                PyHirSsaOp* op = &s->ops[ip];
                if(PyHirSource__header(cfg->source, ip).opcode != OP_UNARY_NOT) continue;
                PyHirFact in = PyHirSsa__fact(s, s->operands[op->operand_base]);
                PyHirFact f = exact(tp_bool, in.truth == PY_HIR_TRUTH_TRUE ? PY_HIR_TRUTH_FALSE :
                                   in.truth == PY_HIR_TRUTH_FALSE ? PY_HIR_TRUTH_TRUE : PY_HIR_TRUTH_UNKNOWN);
                if(!equal_fact(PyHirSsa__fact(s, op->result_base), f)) { PyHirSsa__set_fact(s, op->result_base, f); changed = true; }
            }
            for(unsigned e = 0; e < block->successor_count; ++e) {
                const PyHirSsaEdge* edge = &s->blocks[b].edges[e];
                PyHirValueId base = s->blocks[block->successors[e].block].parameter_base;
                for(unsigned j = 0; j < edge->argument_count; ++j) {
                    PyHirFact f = PyHirSsa__fact(s, s->operands[edge->argument_base+j]);
                    PyHirValueId id = base+j;
                    merged[id] = seen[id] ? join(merged[id], f) : f;
                    seen[id] = 1;
                }
            }
        }
        for(int32_t b = 0; b < cfg->block_count; ++b) {
            for(int32_t j = 0; j < cfg->blocks[b].parameter_count; ++j) {
                PyHirValueId id = s->blocks[b].parameter_base+(unsigned)j;
                if(seen[id] && !equal_fact(PyHirSsa__fact(s, id), merged[id])) { PyHirSsa__set_fact(s, id, merged[id]); changed = true; }
            }
        }
        if(!changed) break;
    }
    for(int32_t ip = 0; ip < cfg->source->source_words.length; ++ip) {
        PyHirSsaOp* op = &s->ops[ip];
        if(!op->present) continue;
        if(PyHirSource__header(cfg->source, ip).opcode == OP_POP_JUMP_IF_FALSE || PyHirSource__header(cfg->source, ip).opcode == OP_POP_JUMP_IF_TRUE) {
            PyHirFact in = PyHirSsa__fact(s, s->operands[op->operand_base]);
            if(in.truth != PY_HIR_TRUTH_UNKNOWN) {
                op->folded_truth = in.truth;
                op->effects = PY_HIR_EFFECT_CONTROL;
            } else if(fast_truth(in)) op->effects = PY_HIR_EFFECT_CONTROL;
            continue;
        }
        if(PyHirSource__header(cfg->source, ip).opcode != OP_UNARY_NOT) continue;
        PyHirFact in = PyHirSsa__fact(s, s->operands[op->operand_base]);
        if(in.truth != PY_HIR_TRUTH_UNKNOWN) {
            op->folded_truth = in.truth == PY_HIR_TRUTH_TRUE ? PY_HIR_TRUTH_FALSE : PY_HIR_TRUTH_TRUE;
            op->effects = 0;
        } else if(fast_truth(in)) {
            op->effects = 0;
        }
    }
}

#if TINYPY_HIR_OPTIMIZE
#include "hir_sccp.inc"
#endif

/* Shared replay checks all operand/edge identities, not merely stack depth.
 * Build assigns fresh IDs; verification independently reconstructs the same
 * ordered definitions and checks every use against the simulated SSA state. */
static bool construct_with_cursor(PyHirSsa* s, FrontendArena* arena, bool verify,
                                  const PyHirSourceOp* source, PyHirValueId* stack,
                                  PyHirValueId* outgoing, unsigned capacity) {
    const PyHirCfg* cfg = s->cfg;

    c11_vector ids = {0};
    ids.elem_size = sizeof(PyHirValueId);
    uint32_t next = 0, cursor = 0;
    for(int32_t b = 0; b < cfg->block_count; ++b) {
        unsigned count = (unsigned)cfg->blocks[b].parameter_count;
        if(count > SSA_MAX_STACK || count > SSA_MAX_VALUES-next) return false;
        if(verify) {
            if(s->blocks[b].parameter_base != (count ? next+1 : 0)) return false;
        } else if(!allocate_ids(s, count, &s->blocks[b].parameter_base)) return false;
        next += count;
    }
    for(int32_t b = 0; b < cfg->block_count; ++b) {
        const PyHirBlock* block = &cfg->blocks[b];
        PyHirSsaBlock* sb = &s->blocks[b];
        unsigned depth = (unsigned)block->parameter_count;
        for(unsigned j=0; j<depth; ++j) stack[j] = sb->parameter_base+j;
        for(int32_t ip = block->start; ip < block->end; ++ip) {
            PyHirFlow flow;
            unsigned keep, results;
            PyHirSourceHeader shape = source ?
                (PyHirSourceHeader){source[ip].opcode, source[ip].immediate, source[ip].target} :
                PyHirSource__header(cfg->source, ip);
            Opcode opcode = (Opcode)shape.opcode;
            /* The CFG cached the flow of every reachable operation (a seed's
             * source matches it: PyHirSource__matches). */
            if(!PyHirCfg__op_flow(cfg, ip, &flow) || !contract(opcode, &flow, &keep, &results) ||
               depth != (unsigned)cfg->depth[ip] || depth < (unsigned)flow.required_depth || results > SSA_MAX_VALUES-next)
                return false;
            PyHirSsaOp* op = &s->ops[ip];
            unsigned req = cursor_only(opcode) ? 0u : (unsigned)flow.required_depth;
            uint16_t semantic_op = cursor_only(opcode) ? OP_NO_OP : shape.opcode;
            /* Branches carry targets, not immediates; a numeric guard keeps its slot. */
            uint16_t semantic_arg = cursor_only(opcode) ||
                (PyHirSource__is_branch(opcode) && opcode != OP_GUARD_NUMERIC_LOCAL &&
                 opcode != OP_GUARD_TUPLE_LOCAL && opcode != OP_GUARD_CTOR) ? 0 : shape.immediate;
            if(verify) {
                if(!op->present || op->opcode != semantic_op || op->arg != semantic_arg || op->operand_count != req || op->operand_base != cursor ||
                   op->result_count != results || op->result_base != (results ? next+1 : 0) ||
                   cursor > s->operand_count || req > s->operand_count-cursor ||
                   (req && memcmp(s->operands+cursor, stack+depth-req, req*sizeof(*stack)))) return false;
            } else {
                op->present = 1;
                op->opcode = semantic_op;
                op->arg = semantic_arg;
                op->effects = PyHirSsa__effects(opcode);
                op->operand_count = (uint16_t)req;
                op->result_count = (uint16_t)results;
                if(!append_ids(arena,&ids,stack+depth-req,req,&op->operand_base) ||
                   !allocate_ids(s,results,&op->result_base)) return false;
            }
            next += results;
            cursor += req;
            if(ip+1 == block->end && block->successor_count) {
                for(unsigned e=0; e<block->successor_count; ++e) {
                    unsigned out_depth;
                    memcpy(outgoing, stack, depth*sizeof(*stack));
                    if(!transfer(opcode,&flow,op,outgoing,depth,keep,
                                 block->successors[e].kind != PY_HIR_EDGE_FALLTHROUGH,capacity,&out_depth) ||
                       out_depth != (unsigned)cfg->blocks[block->successors[e].block].parameter_count) return false;
                    PyHirSsaEdge* edge = &sb->edges[e];
                    const bool opaque=block->successors[e].kind==PY_HIR_EDGE_HANDLER_ENTRY;
                    if(opaque) {
                        if(out_depth>SSA_MAX_VALUES-next) return false;
                        if(verify) {
                            if(edge->opaque_base!=(out_depth ? next+1u : 0)) return false;
                        } else {
                            PyHirValueId base;
                            if(!allocate_ids(s,out_depth,&base)) return false;
                            edge->opaque_base = base;
                        }
                        for(unsigned j=0;j<out_depth;++j) outgoing[j]=edge->opaque_base+j;
                        next+=out_depth;
                    } else if(verify && edge->opaque_base) return false;
                    if(verify) {
                        if(edge->argument_count != out_depth || edge->argument_base != cursor ||
                           cursor > s->operand_count || out_depth > s->operand_count-cursor ||
                           (out_depth && memcmp(s->operands+cursor,outgoing,out_depth*sizeof(*outgoing)))) return false;
                    } else {
                        edge->argument_count = (uint16_t)out_depth;
                        if(!append_ids(arena,&ids,outgoing,out_depth,&edge->argument_base)) return false;
                    }
                    cursor += out_depth;
                }
            } else if(flow.has_fallthrough && !transfer(opcode,&flow,op,stack,depth,keep,false,capacity,&depth)) return false;
        }
    }
    if(verify) return cursor == s->operand_count && next == s->value_count;
    s->operands = ids.data;
    s->operand_count = (uint32_t)ids.length;
    return true;
}

static bool construct(PyHirSsa* s, FrontendArena* arena, bool verify, const PyHirSourceOp* source) {
    const int32_t depth=s->cfg->max_stack;
    if(depth<0 || (uint32_t)depth>PY_HIR_STRUCT_MAX_CURSOR) return false;
    PyHirValueId stack[SSA_MAX_STACK], outgoing[SSA_MAX_STACK];
    if((unsigned)depth<=SSA_MAX_STACK)
        return construct_with_cursor(s,arena,verify,source,stack,outgoing,SSA_MAX_STACK);
    /* Large, purely structural bodies need a cursor sized to their verified
     * depth. It is not retained in the graph and verification owns its own
     * scratch as well. Special-control snapshots still require the ABI-sized
     * canonical prefix, so do not enlarge those maps implicitly. */
    if(s->opaque_control) return false;
    FrontendArena scratch={0};
    PyHirValueId* storage=FrontendArena__alloc(&scratch,2u*(size_t)depth*sizeof(*storage));
    bool ok=storage && construct_with_cursor(s,arena,verify,source,storage,storage+depth,(unsigned)depth);
    FrontendArena__destroy(&scratch);
    return ok;
}

bool PyHirSsa__verify(const PyHirSsa* ssa) {
    if(!ssa || !ssa->cfg || !ssa->blocks || !ssa->ops ||
       (ssa->operand_count && !ssa->operands) ||
       ssa->operand_count > SSA_MAX_OPERANDS || ssa->value_count > SSA_MAX_VALUES ||
       !PyHirCfg__verify(ssa->cfg)) return false;
    /* Replay never writes to the graph in verification mode. */
    PyHirSsa copy = *ssa;
    return ssa->opaque_control == PyHirSsa__has_opaque_control(ssa->cfg) &&
           construct(&copy,NULL,true,NULL) &&
           (!ssa->locals || PyHirLocals__verify(ssa->locals,ssa)) &&
           (ssa->opaque_control ? ssa->control && PyHirControl__verify(ssa->control,ssa) : !ssa->control);
}

static bool build_structural(PyHirSsa* out, FrontendArena* arena, const PyHirCfg* cfg,
                             const PyHirSourceOp* source) {
    if(!out) return false;
    *out = (PyHirSsa){0};
    if(!arena || !cfg || !cfg->source || cfg->max_stack<0 || (uint32_t)cfg->max_stack > PY_HIR_STRUCT_MAX_CURSOR ||
       cfg->source->source_words.length < 1 || (unsigned)cfg->source->source_words.length > SSA_MAX_OPS ||
       cfg->block_count < 1 || (unsigned)cfg->block_count > SSA_MAX_OPS+1 ||
       (TINYPY_HIR_VERIFY && !PyHirCfg__verify(cfg))) return false;
    PyHirSsa s = {0};
    s.cfg = cfg;
    s.opaque_control = PyHirSsa__has_opaque_control(cfg);
    s.blocks = FrontendArena__calloc(arena,(size_t)cfg->block_count,sizeof(*s.blocks));
    s.ops = FrontendArena__calloc(arena,(size_t)cfg->source->source_words.length,sizeof(*s.ops));
    if(!s.blocks || !s.ops || !construct(&s,arena,false,source) ||
       (TINYPY_HIR_VERIFY && !construct(&s,NULL,true,NULL))) return false;
    if(s.opaque_control) {
        PyHirControl* control=FrontendArena__alloc(arena,sizeof(*control));
        if(!control || !PyHirControl__build(control,arena,&s)) return false;
        s.control=control;
    }
    *out = s;
    return true;
}

bool PyHirSsa__build_structural(PyHirSsa* out, FrontendArena* arena, const PyHirCfg* cfg) {
    return build_structural(out, arena, cfg, NULL);
}

bool PyHirSsa__build_source(PyHirSsa* out, FrontendArena* arena, const PyHirCfg* cfg,
                          const PyHirSourceOp* source, int32_t count) {
    if(!out) return false;
    *out = (PyHirSsa){0};
    if(!cfg || !cfg->source || !source || count < 1 || (unsigned)count > SSA_MAX_OPS ||
       count != PyHirSource__count(cfg->source)) return false;
    /* Validate even unreachable source operations before accepting a seed. */
    if(!PyHirSource__matches(cfg->source, source, count)) return false;
    return build_structural(out, arena, cfg, source);
}

static bool analyze(PyHirSsa* s, FrontendArena* arena, bool lean);
static bool build_full(PyHirSsa* out, FrontendArena* arena, const PyHirCfg* cfg, bool lean);
bool PyHirSsa__build(PyHirSsa* out, FrontendArena* arena, const PyHirCfg* cfg) {
    return build_full(out, arena, cfg, false);
}
bool PyHirSsa__build_lean(PyHirSsa* out, FrontendArena* arena, const PyHirCfg* cfg) {
    return build_full(out, arena, cfg, true);
}

static bool build_full(PyHirSsa* out, FrontendArena* arena, const PyHirCfg* cfg, bool lean) {
    if(!out) return false;
    *out = (PyHirSsa){0};
    if(!arena || !cfg || !cfg->source || cfg->max_stack > (int)SSA_MAX_STACK ||
       cfg->source->source_words.length < 1 || (unsigned)cfg->source->source_words.length > SSA_OPT_MAX_OPS ||
       cfg->block_count < 1 || (unsigned)cfg->block_count > SSA_OPT_MAX_OPS+1) return false;
    PyHirSsa s = {0};
    s.cfg = cfg;
    s.opaque_control = PyHirSsa__has_opaque_control(cfg);
    s.blocks = FrontendArena__calloc(arena,(size_t)cfg->block_count,sizeof(*s.blocks));
    s.ops = FrontendArena__calloc(arena,(size_t)cfg->source->source_words.length,sizeof(*s.ops));
    if(!s.blocks || !s.ops || !construct(&s,arena,false,NULL)) return false;
    if(!analyze(&s, arena, lean)) return false;
    *out = s;
    return true;
}

bool PyHirSsa__analyze(PyHirSsa* s, FrontendArena* arena) { return analyze(s, arena, false); }
bool PyHirSsa__analyze_lean(PyHirSsa* s, FrontendArena* arena) { return analyze(s, arena, true); }

static bool analyze(PyHirSsa* s, FrontendArena* arena, bool lean) {
    const PyHirCfg* cfg = s->cfg;
    s->traced = NULL;
    if(cfg->max_stack > (int)SSA_MAX_STACK || (unsigned)cfg->source->source_words.length > SSA_OPT_MAX_OPS ||
       s->value_count > SSA_OPT_MAX_VALUES || s->operand_count > SSA_OPT_MAX_OPERANDS) return false;
    const size_t count = (size_t)s->value_count+1;
    s->fact_meta = FrontendArena__calloc(arena, count, sizeof(*s->fact_meta));
    if(!s->fact_meta) return false;
    s->fact_integers = NULL;
    /* The only producers of integer constants are literals and operations
     * on already-known integers. No literal means no cold payload array. */
    if(!s->opaque_control || TINYPY_HIR_SPECIAL_SCCP) {
        for(int32_t ip = 0; ip < cfg->source->source_words.length; ++ip) {
            const PyHirSsaOp* op = &s->ops[ip];
            if(!op->present) continue;
            if(op->opcode == OP_LOAD_SMALL_INT ||
               (op->opcode == OP_LOAD_CONST && op->arg < cfg->source->consts.length &&
                cfg->source->consts.data &&
                c11__getitem(py_TValue, &cfg->source->consts, op->arg).type == tp_int)) {
                s->fact_integers = FrontendArena__alloc(arena, count*sizeof(*s->fact_integers));
                if(!s->fact_integers) return false;
                break;
            }
        }
    }
#if TINYPY_HIR_LOCAL_SSA
    /* Lowering never needs the frame-version graph: its only optimizing
     * consumer rescans the block (PyHirLocals__literal_source). Verifying
     * builds still construct it to cross-check that scan. */
    if(cfg->source->nlocals > 0 && (!lean || TINYPY_HIR_VERIFY)) {
        PyHirLocals* locals = FrontendArena__alloc(arena,sizeof(*locals));
        if(locals && PyHirLocals__build(locals,arena,s)) s->locals = locals;
    }
#endif
    if(s->opaque_control && !s->control) {
        PyHirControl* control=FrontendArena__alloc(arena,sizeof(*control));
        if(!control || !PyHirControl__build(control,arena,s)) return false;
        s->control=control;
    }
    if(TINYPY_HIR_VERIFY && !PyHirSsa__verify(s)) return false;
    /* The special-control solver conservatively merges opaque snapshots
     * at handlers/resumptions. Only ordinary conditional edges are pruned. */
    if(s->opaque_control && (!TINYPY_HIR_SPECIAL_SCCP || !TINYPY_HIR_OPTIMIZE)) {
        for(PyHirValueId id=1;id<=s->value_count;++id) s->fact_meta[id] = PY_HIR_FACT_DEFINED;
        return true;
    }
    FrontendArena solver = {.minimum_capacity = 512};
#if TINYPY_HIR_OPTIMIZE
    if(!sccp(s, &solver, arena)) {
        s->traced = NULL;
        FrontendArena__reset(&solver);
        /* Never publish facts from an incomplete optimistic fixed point. */
        memset(s->fact_meta, 0, count*sizeof(*s->fact_meta));
        if(s->opaque_control) {
            for(PyHirValueId id=1;id<=s->value_count;++id)
                s->fact_meta[id] = PY_HIR_FACT_DEFINED;
        } else infer(s, &solver);
    }
#else
    infer(s,&solver);
#endif
    FrontendArena__destroy(&solver);
    return true;
}

void PyHirSsa__reachable(const PyHirSsa* s, uint8_t* live, int32_t* work) {
    const PyHirCfg* cfg = s->cfg;

    memset(live, 0, (size_t)cfg->block_count);
    int32_t count = 1;
    live[0] = 1;
    work[0] = 0;
    while(count) {
        int32_t id = work[--count];
        const PyHirBlock* b = &cfg->blocks[id];
        if(b->start == b->end) continue;
        int32_t last = b->end - 1;
        Opcode op = (Opcode)PyHirSource__header(cfg->source, last).opcode;
        uint8_t truth = s->ops[last].folded_truth;
        bool known = truth != PY_HIR_TRUTH_UNKNOWN &&
                     (op == OP_POP_JUMP_IF_TRUE || op == OP_POP_JUMP_IF_FALSE ||
                      op == OP_JUMP_IF_TRUE_OR_POP || op == OP_JUMP_IF_FALSE_OR_POP);
        bool take = (truth == PY_HIR_TRUTH_TRUE) ==
                    (op == OP_POP_JUMP_IF_TRUE || op == OP_JUMP_IF_TRUE_OR_POP);
        for(unsigned e = 0; e < b->successor_count; ++e) {
            PyHirEdge edge = b->successors[e];
            if(known && take != (edge.kind == PY_HIR_EDGE_BRANCH)) continue;
            if(!live[edge.block]) {
                live[edge.block] = 1;
                work[count++] = edge.block;
            }
        }
    }
}

void PyHirLinear__init(PyHirLinearBuilder* b, bool enabled) {
    *b = (PyHirLinearBuilder){0};
    b->ops.elem_size = sizeof(PyHirSsaOp);
    b->operands.elem_size = sizeof(PyHirValueId);
    b->active = enabled;
}

void PyHirLinear__emit(PyHirLinearBuilder* b, FrontendArena* arena, Opcode opcode, uint16_t arg) {
    if(!b->active) return;
    if((unsigned)b->ops.length >= SSA_MAX_OPS) { b->active = false; return; }
    /* Branches and special-control operations are left to the whole-CFG
     * builder until the parser owns block parameters and exceptional edges. */
    if(opcode == OP_BEGIN_TRY) { b->active = false; return; }
    const Bytecode shape = {(uint16_t)opcode, arg};
    const CodeObject empty = {0};
    PyHirFlow flow;
    if(!PyHirCfg__flow(&empty, &shape, b->ops.length, &flow) || flow.has_branch) {
        b->active = false; return;
    }
    PyHirSsaOp node = {0};
    if(!b->terminated) {
        unsigned keep, results, next;
        if(!contract(opcode, &flow, &keep, &results) || b->depth < (unsigned)flow.required_depth ||
           results > SSA_MAX_VALUES - b->value_count) { b->active = false; return; }
        if(!b->cursor) b->cursor = FrontendArena__alloc(arena, SSA_MAX_STACK * sizeof(*b->cursor));
        if(!b->cursor) { b->active = false; return; }
        node.present = 1;
        node.opcode = cursor_only(opcode) ? OP_NO_OP : (uint16_t)opcode;
        node.arg = cursor_only(opcode) ? 0 : arg;
        node.effects = PyHirSsa__effects(opcode);
        node.operand_count = cursor_only(opcode) ? 0 : (uint16_t)flow.required_depth;
        node.result_count = (uint16_t)results;
        node.result_base = results ? b->value_count + 1u : 0;
        if(!append_ids(arena, &b->operands, b->cursor + b->depth - node.operand_count,
                       node.operand_count, &node.operand_base)) { b->active = false; return; }
        b->value_count += results;
        if(flow.has_fallthrough) {
            if(!transfer(opcode, &flow, &node, b->cursor, b->depth, keep, false, SSA_MAX_STACK, &next)) {
                b->active = false; return;
            }
            b->depth = next;
        } else b->terminated = true;
    }
    FrontendArena__push(PyHirSsaOp, arena, &b->ops, node);
}

bool PyHirLinear__finish(const PyHirLinearBuilder* b, PyHirSsa* out,
                         FrontendArena* arena, const PyHirCfg* cfg) {
    *out = (PyHirSsa){0};
    if(!b->active || !b->terminated || b->ops.length != cfg->source->source_words.length ||
       cfg->block_count != 1 || cfg->blocks[0].parameter_count || cfg->blocks[0].successor_count ||
       PyHirSsa__has_opaque_control(cfg)) return false;
    PyHirSsa s = {0};
    s.cfg = cfg;
    s.blocks = FrontendArena__calloc(arena, 1, sizeof(*s.blocks));
    s.ops = FrontendArena__alloc(arena, (size_t)b->ops.length * sizeof(*s.ops));
    if(!s.blocks || !s.ops) return false;
    memcpy(s.ops, b->ops.data, (size_t)b->ops.length * sizeof(*s.ops));
    s.operands = b->operands.data;
    s.operand_count = (uint32_t)b->operands.length;
    s.value_count = b->value_count;
    /* Independent replay validates the parser's graph against the source
     * projection. It never constructs the operand graph a second time. */
    if(!construct(&s, NULL, true, NULL)) return false;
    *out = s;
    return true;
}
