#include "tinypy/compiler/hir_cfg.h"
#include "tinypy/compiler/hir_source.h"
#include "tinypy/compiler/arena.h"

#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

uint64_t PyHirCfg__entry_bound(const FuncDecl* decl) {
    uint64_t bound = 0;
    if(!decl) return bound;
    c11__foreach(int32_t, &decl->args, index) {
        if(*index >= 0 && *index < 64) bound |= UINT64_C(1) << *index;
    }
    c11__foreach(FuncDeclKwArg, &decl->kwargs, kv) {
        if(kv->index >= 0 && kv->index < 64) bound |= UINT64_C(1) << kv->index;
    }
    if(decl->starred_arg >= 0 && decl->starred_arg < 64)
        bound |= UINT64_C(1) << decl->starred_arg;
    if(decl->starred_kwarg >= 0 && decl->starred_kwarg < 64)
        bound |= UINT64_C(1) << decl->starred_kwarg;
    return bound;
}

static bool is_binary_opcode(Opcode op) {
    return op >= OP_BINARY_ADD && op <= OP_COMPARE_GE;
}

static bool flow_impl(const CodeObject* co, Opcode op, uint16_t arg, int32_t region,
                      int64_t target, PyHirFlow* out) {
    if(co == NULL || out == NULL) return false;
    memset(out, 0, sizeof(*out));
    out->has_fallthrough = true;

    if(is_binary_opcode(op) || op == OP_IS_OP || op == OP_CONTAINS_OP) {
        out->required_depth = 2;
        out->fall_effect = -1;
        return true;
    }

    switch(op) {
        case OP_BEGIN_TRY: {
            const int32_t block = region;
            if(block < 0 || block >= co->blocks.length || co->blocks.data == NULL) return false;
            out->has_branch = true;
            out->target = c11__getitem(CodeBlock, &co->blocks, block).end;
            out->required_depth = arg;
            out->branch_effect = -(int32_t)arg;
            break;
        }
        case OP_NO_OP:
        case OP_CAPTURE_NAME:
        case OP_CAPTURE_SCOPE:
        case OP_END_TRY:
        case OP_HANDLE_EXCEPTION:
        case OP_DELETE_FAST:
        case OP_MAKE_CELL:
        case OP_DELETE_DEREF:
        case OP_DELETE_GLOBAL:
        case OP_DELETE_NAME: break;

        case OP_SAVE_RETURN:
        case OP_EXCEPTION_MATCH:
        case OP_GET_AWAITABLE:
        case OP_AWAIT:
        case OP_YIELD_FROM:
        case OP_GET_AITER:
        case OP_BUILD_IMAG:
        case OP_UNARY_NEGATIVE:
        case OP_UNARY_NOT:
        case OP_UNARY_INVERT:
        case OP_UNARY_POSITIVE:
        case OP_UNARY_STAR:
        case OP_GET_ITER:
        case OP_BEGIN_CLASS:
        case OP_LOAD_ATTR:
        case OP_FORMAT_STRING: out->required_depth = 1; break;
        case OP_ROT_TWO: out->required_depth = 2; break;
        case OP_ROT_THREE: out->required_depth = 3; break;

        case OP_YIELD_RESUME:
        case OP_PUSH_EXCEPTION:
        case OP_LOAD_CONST:
        case OP_LOAD_NONE:
        case OP_LOAD_TRUE:
        case OP_LOAD_FALSE:
        case OP_LOAD_SMALL_INT:
        case OP_LOAD_NAME_AS_INT:
        case OP_LOAD_ELLIPSIS:
        case OP_LOAD_FUNCTION:
        case OP_LOAD_NULL:
        case OP_LOAD_FAST:
        case OP_LOAD_DEREF:
        case OP_LOAD_NONLOCAL:
        case OP_LOAD_GLOBAL:
        case OP_LOAD_NAME:
        case OP_LOAD_CLASS_GLOBAL:
        case OP_LOAD_SELF_ATTR:
        case OP_IMPORT_PATH:
        case OP_BUILD_BYTES: out->fall_effect = 1; break;
        case OP_DUP_TOP:
        case OP_GET_ANEXT:
        case OP_LOAD_METHOD:
        case OP_WITH_ENTER:
            out->required_depth = 1;
            out->fall_effect = 1;
            break;
        case OP_DUP_TOP_TWO:
            out->required_depth = 2;
            out->fall_effect = 2;
            break;
        case OP_ASYNC_WITH_ENTER:
            out->required_depth = 1;
            out->fall_effect = 2;
            break;
        case OP_ASYNC_WITH_EXIT:
            out->required_depth = (arg & 2) ? 3 : 2;
            out->fall_effect = -1;
            break;
        case OP_YIELD_VALUE:
            out->required_depth = arg == 1 ? 0 : 1;
            out->fall_effect = -out->required_depth;
            break;
        case OP_END_ASYNC_FOR:
            out->required_depth = 1;
            out->has_fallthrough = false;
            out->has_branch = true;
            out->target = target;
            out->branch_effect = -1;
            break;
        case OP_RE_RAISE: case OP_RAISE_CURRENT:
            out->has_fallthrough = false;
            out->terminal = true;
            break;

        case OP_POP_TOP:
        case OP_STORE_FAST:
        case OP_STORE_DEREF:
        case OP_STORE_CLOSURE:
        case OP_STORE_GLOBAL:
        case OP_STORE_NAME:
        case OP_PRINT_EXPR:
        case OP_POP_IMPORT_STAR:
        case OP_END_CLASS:
        case OP_STORE_CLASS_ATTR:
        case OP_ADD_CLASS_ANNOTATION:
        case OP_WITH_EXIT:
        case OP_STORE_SELF_ATTR:
        case OP_DELETE_ATTR:
            out->required_depth = 1;
            out->fall_effect = -1;
            break;
        case OP_LIST_APPEND:
        case OP_SET_ADD:
            out->required_depth = 3;
            out->fall_effect = -1;
            break;
        case OP_DICT_ADD:
            out->required_depth = 4;
            out->fall_effect = -2;
            break;
        case OP_LOAD_SUBSCR:
        case OP_MATCH_PATTERN:
            out->required_depth = 2;
            out->fall_effect = -1;
            break;
        case OP_STORE_ATTR:
        case OP_DELETE_SUBSCR:
            out->required_depth = 2;
            out->fall_effect = -2;
            break;
        case OP_STORE_SUBSCR:
            out->required_depth = 3;
            out->fall_effect = -3;
            break;
        case OP_BUILD_TUPLE:
        case OP_BUILD_LIST:
        case OP_BUILD_SET:
        case OP_BUILD_STRING:
            out->required_depth = arg;
            out->fall_effect = 1 - out->required_depth;
            break;
        case OP_BUILD_DICT:
            out->required_depth = (int32_t)arg * 2;
            out->fall_effect = 1 - out->required_depth;
            break;
        case OP_BUILD_SLICE:
            out->required_depth = 3;
            out->fall_effect = -2;
            break;
        case OP_UNPACK_SEQUENCE:
            out->required_depth = 1;
            out->fall_effect = (int32_t)arg - 1;
            break;
        case OP_UNPACK_EX:
            out->required_depth = 1;
            out->fall_effect = (arg & 255u) + (arg >> 8);
            break;
        case OP_JUMP_FORWARD:
        case OP_LOOP_CONTINUE:
        case OP_LOOP_BREAK:
            out->has_fallthrough = false;
            out->has_branch = true;
            out->target = target;
            break;
        case OP_POP_JUMP_IF_NOT_MATCH:
            out->required_depth = 2;
            out->has_branch = true;
            out->target = target;
            out->fall_effect = out->branch_effect = -2;
            break;
        case OP_POP_JUMP_IF_FALSE:
        case OP_POP_JUMP_IF_TRUE:
        case OP_GUARD_CTOR: /* pops the class on both edges */
            out->required_depth = 1;
            out->has_branch = true;
            out->target = target;
            out->fall_effect = out->branch_effect = -1;
            break;
        case OP_JUMP_IF_TRUE_OR_POP:
        case OP_JUMP_IF_FALSE_OR_POP:
            out->required_depth = 1;
            out->has_branch = true;
            out->target = target;
            out->fall_effect = -1;
            break;
        case OP_SHORTCUT_IF_FALSE_OR_POP:
            out->required_depth = 2;
            out->has_branch = true;
            out->target = target;
            out->fall_effect = out->branch_effect = -1;
            break;
        case OP_FOR_ITER:
            out->required_depth = 1;
            out->has_branch = true;
            out->target = target;
            out->fall_effect = 1;
            out->branch_effect = -1;
            break;
        case OP_GUARD_RANGE_LOOP:
            /* The iterator stays on both edges (refined on the fallthrough). */
            out->required_depth = 1;
            out->has_branch = true;
            out->target = target;
            break;
        case OP_GUARD_NUMERIC_LOCAL:
        case OP_GUARD_RESUME:
        case OP_GUARD_TUPLE_LOCAL:
            out->has_branch = true;
            out->target = target;
            break;
        case OP_CALL:
        case OP_CALL_VARGS:
            out->required_depth = 2 + (int32_t)(arg & 255u) + (int32_t)(arg >> 8) * 2;
            out->fall_effect = 1 - out->required_depth;
            break;
        case OP_RETURN_VALUE:
        case OP_RAISE:
        case OP_RAISE_ASSERT:
            out->has_fallthrough = false;
            out->terminal = true;
            out->required_depth = op == OP_RETURN_VALUE ? arg == BC_NOARG :
                                  op == OP_RAISE || arg != 0;
            out->fall_effect = -out->required_depth;
            break;
        default: return false;
    }
    return true;
}

bool PyHirCfg__flow(const CodeObject* co, const Bytecode* bc, int32_t ip, PyHirFlow* out) {
    if(!co || !bc || !out) return false;
    int32_t region = -1;
    if(bc->op == OP_BEGIN_TRY) {
        if(ip < 0 || ip >= co->source_words.length || !co->source_locations.data) return false;
        region = PyHirSource__location(co, ip).iblock;
    }
    return flow_impl(co, (Opcode)bc->op, bc->arg, region, (int64_t)ip + (int16_t)bc->arg, out);
}

bool PyHirCfg__flow_source(const CodeObject* co, const PyHirSourceOp* op, PyHirFlow* out) {
    if(!op) return false;
    return flow_impl(co, (Opcode)op->opcode, op->immediate, op->region, op->target, out);
}

bool PyHirCfg__flow_at(const CodeObject* co, int32_t ip, PyHirFlow* out) {
    if(!co || ip < 0 || ip >= co->source_words.length || !co->source_words.data) return false;
    PyHirSourceHeader shape = PyHirSource__header(co, ip);
    int32_t region = -1;
    if(shape.opcode == OP_BEGIN_TRY) region = PyHirSource__location(co, ip).iblock;
    if(co->source_packed && PyHirSource__is_branch((Opcode)shape.opcode) &&
       (shape.target < 0 || shape.target >= co->source_words.length)) return false;
    if(co->source_packed && !PyHirSource__is_branch((Opcode)shape.opcode) &&
       (c11__getitem(uint32_t,&co->source_words,ip)>>8)>UINT16_MAX) return false;
    return flow_impl(co, (Opcode)shape.opcode, shape.immediate, region, shape.target, out);
}

static PyHirSourceHeader source_shape(const CodeObject* co, const PyHirSourceOp* source, int32_t ip) {
    return source ? (PyHirSourceHeader){source[ip].opcode, source[ip].immediate, source[ip].target} : PyHirSource__header(co, ip);
}

static bool source_flow(const CodeObject* co,
                        const PyHirSourceOp* source, int32_t ip, PyHirFlow* out) {
    return source ? PyHirCfg__flow_source(co, &source[ip], out) :
                    PyHirCfg__flow_at(co, ip, out);
}

static bool fail(PyHirCfgError* e, PyHirCfgStatus status, int32_t ip, const char* fmt, ...) {
    if(e != NULL) {
        e->status = status;
        e->ip = ip;
        va_list args;
        va_start(args, fmt);
        vsnprintf(e->message, sizeof(e->message), fmt, args);
        va_end(args);
    }
    return false;
}

static bool merge_depth(int32_t* depth, int64_t target, int64_t value, int32_t n,
                        int32_t* work, int32_t* work_len, PyHirCfgError* error, int32_t from) {
    if(target < 0 || target > n)
        return fail(error, PY_HIR_CFG_INVALID, from, "jump target outside bytecode range");
    if(value < 0 || value > INT32_MAX)
        return fail(error, PY_HIR_CFG_STACK_MISMATCH, from, "invalid operand depth");
    if(depth[target] == PY_HIR_DEPTH_UNKNOWN) {
        depth[target] = (int32_t)value;
        work[(*work_len)++] = (int32_t)target;
    } else if(depth[target] != value) {
        return fail(error, PY_HIR_CFG_STACK_MISMATCH, from, "inconsistent incoming operand depth at %d", (int)target);
    }
    return true;
}

static uint64_t transfer_bound(const PyHirSourceHeader* op, uint64_t mask) {
    if(op->immediate < 64) {
        const uint64_t bit = UINT64_C(1) << op->immediate;
        if(op->opcode == OP_STORE_FAST) return mask | bit;
        if(op->opcode == OP_DELETE_FAST) return mask & ~bit;
    }
    return mask;
}

typedef struct BlockFacts {
    uint64_t in;
    uint64_t gen;
    uint64_t keep;
    bool seen;
    bool queued;
} BlockFacts;

/* Only change the facts of blocks reached by a changed predecessor. Each bit
 * can be lost at most once after a block's first visit. */
static void solve_bound(PyHirCfg* cfg, BlockFacts* facts, int32_t* work, uint64_t entry_bound,
                        const PyHirSourceOp* source) {

    facts[0].in = entry_bound;
    facts[0].seen = facts[0].queued = true;
    int32_t count = 1;
    work[0] = 0;
    while(count > 0) {
        int32_t id = work[--count];
        BlockFacts* f = &facts[id];
        f->queued = false;
        const uint64_t output = (f->in & f->keep) | f->gen;
        const PyHirBlock* block = &cfg->blocks[id];
        for(uint8_t i = 0; i < block->successor_count; ++i) {
            const int32_t next = block->successors[i].block;
            BlockFacts* dest = &facts[next];
            uint64_t merged = dest->seen ? dest->in & output : output;
            if(dest->seen && dest->in == merged) continue;
            dest->in = merged;
            dest->seen = true;
            if(!dest->queued) {
                work[count++] = next;
                dest->queued = true;
            }
        }
    }
    for(int32_t i = 0; i < cfg->block_count; ++i) {
        const PyHirBlock* block = &cfg->blocks[i];
        uint64_t mask = facts[i].in;
        for(int32_t ip = block->start; ip < block->end; ++ip) {
            PyHirSourceHeader shape = source_shape(cfg->source, source, ip);
            unsigned local = 64;
            if(shape.opcode == OP_LOAD_FAST) local = shape.immediate;
            else if(shape.opcode == OP_LOAD_SELF_ATTR || shape.opcode == OP_STORE_SELF_ATTR) local = 0;
            if(local < 64 && (mask & (UINT64_C(1) << local)))
                cfg->bound_reads[(uint32_t)ip >> 3] |= (uint8_t)(1u << ((uint32_t)ip & 7u));
            mask = transfer_bound(&shape, mask);
        }
    }
}

/* Special control (PyHirSsa__has_opaque_control): handlers, classes,
 * suspension and context managers carry opaque frame state. */
static bool opaque_opcode(Opcode op) {
    switch(op) {
        case OP_BEGIN_TRY: case OP_END_TRY: case OP_HANDLE_EXCEPTION: case OP_EXCEPTION_MATCH:
        case OP_PUSH_EXCEPTION: case OP_RE_RAISE: case OP_RAISE_CURRENT:
        case OP_MAKE_CELL: case OP_LOAD_DEREF: case OP_STORE_DEREF: case OP_DELETE_DEREF:
        case OP_STORE_CLOSURE:
        case OP_BEGIN_CLASS: case OP_END_CLASS:
        case OP_ADD_CLASS_ANNOTATION: case OP_STORE_CLASS_ATTR: case OP_LOAD_CLASS_GLOBAL:
        case OP_AWAIT: case OP_YIELD_FROM: case OP_YIELD_VALUE: case OP_YIELD_RESUME:
        case OP_GET_AWAITABLE: case OP_GET_AITER: case OP_GET_ANEXT: case OP_END_ASYNC_FOR:
        case OP_ASYNC_WITH_ENTER: case OP_ASYNC_WITH_EXIT: case OP_FOR_ITER_YIELD_VALUE:
        case OP_WITH_ENTER: case OP_WITH_EXIT: return true;
        default: return false;
    }
}

bool PyHirCfg__opaque_opcode(Opcode op) { return opaque_opcode(op); }

bool PyHirCfg__handler_opcode(Opcode op) {
    switch(op) {
        case OP_BEGIN_TRY: case OP_END_TRY: case OP_HANDLE_EXCEPTION: case OP_EXCEPTION_MATCH:
        case OP_PUSH_EXCEPTION: case OP_RE_RAISE: case OP_RAISE_CURRENT: return true;
        default: return false;
    }
}

static bool needs_canonical_stack(Opcode op, const PyHirFlow* flow) {
    /* All branch operands are conservatively reserved, plus the non-branch
     * instructions whose lowering materializes the entire stack. */
    return flow->has_branch || op == OP_BEGIN_CLASS || op == OP_ASYNC_WITH_EXIT;
}

static bool build_cfg_impl(PyHirCfg* out, FrontendArena* arena, FrontendArena* scratch, const CodeObject* co,
                      uint64_t entry_bound, const PyHirSourceOp* source, PyHirCfgError* error) {
    if(error != NULL) *error = (PyHirCfgError){PY_HIR_CFG_OK, -1, {0}};
    if(out == NULL) return fail(error, PY_HIR_CFG_INVALID, -1, "null HIR output");
    *out = (PyHirCfg){0};
    if(co == NULL || arena == NULL || co->source_words.length < 0 || co->source_words.length >= INT32_C(0x20000000) ||
       (co->source_words.length != 0 && co->source_words.data == NULL))
        return fail(error, PY_HIR_CFG_INVALID, -1, "invalid HIR source");
    const int32_t n = co->source_words.length;
    const size_t count = (size_t)n + 1;
    if(count > SIZE_MAX / sizeof(uint64_t))
        return fail(error, PY_HIR_CFG_OOM, -1, "HIR size overflow");
    PyHirCfg cfg = {0};
    cfg.source = co;
    cfg.depth = FrontendArena__alloc(arena, count * sizeof(*cfg.depth));
    cfg.leader = FrontendArena__calloc(arena, count, sizeof(*cfg.leader));
    cfg.bound_reads = FrontendArena__calloc(arena, (count + 7u) / 8u, 1);
    cfg.flows = FrontendArena__calloc(arena, count, sizeof(*cfg.flows));
    /* Tiny bodies fit on the native compiler stack; large worklists are
     * allocated separately and released before SSA construction. */
    int32_t inline_work[32];
    int32_t* work = count <= 32 ? inline_work : FrontendArena__alloc(scratch, count * sizeof(*work));
    if(cfg.depth == NULL || cfg.leader == NULL || cfg.bound_reads == NULL || cfg.flows == NULL || work == NULL)
        return fail(error, PY_HIR_CFG_OOM, -1, "out of memory building HIR");
    for(int32_t i = 0; i <= n; ++i) cfg.depth[i] = PY_HIR_DEPTH_UNKNOWN;
    cfg.depth[0] = 0;
    cfg.leader[0] = 1;

    bool has_delete_fast = false;
    for(int32_t i = 0; i < n; ++i) {
        PyHirSourceHeader shape = source_shape(co, source, i);
        cfg.has_handlers |= shape.opcode == OP_BEGIN_TRY;
        has_delete_fast |= shape.opcode == OP_DELETE_FAST;
    }
    bool opaque = cfg.has_handlers, other_opaque = false;
    int32_t work_len = 1;
    work[0] = 0;
    while(work_len > 0) {
        const int32_t ip = work[--work_len];
        const int32_t current = cfg.depth[ip];
        if(current > cfg.max_stack) cfg.max_stack = current;
        if(ip == n) continue;
        PyHirFlow flow;
        PyHirSourceHeader shape = source_shape(co, source, ip);
        if(!source_flow(co, source, ip, &flow))
            return fail(error, PY_HIR_CFG_UNSUPPORTED, ip, "unsupported or malformed opcode %u", (unsigned)shape.opcode);
        if(current < flow.required_depth)
            return fail(error, PY_HIR_CFG_STACK_MISMATCH, ip, "opcode %u requires %d operands, has %d",
                        (unsigned)shape.opcode, flow.required_depth, current);
        /* Each reachable operation is visited once: its depth is set once. */
        if(flow.required_depth > INT16_MAX || flow.fall_effect < INT16_MIN || flow.fall_effect > INT16_MAX ||
           flow.branch_effect < INT16_MIN || flow.branch_effect > INT16_MAX)
            return fail(error, PY_HIR_CFG_UNSUPPORTED, ip, "operation stack effect too large");
        cfg.flows[ip] = (PyHirOpFlow){
            .target = flow.has_branch && flow.target >= 0 && flow.target <= n ? (int32_t)flow.target : 0,
            .required_depth = (int16_t)flow.required_depth,
            .fall_effect = (int16_t)flow.fall_effect,
            .branch_effect = (int16_t)flow.branch_effect,
            .flags = (uint8_t)(PY_HIR_OP_FLOW_KNOWN | (flow.has_fallthrough ? PY_HIR_OP_FLOW_FALLTHROUGH : 0) |
                               (flow.has_branch ? PY_HIR_OP_FLOW_BRANCH : 0) |
                               (flow.terminal ? PY_HIR_OP_FLOW_TERMINAL : 0)),
        };
        opaque |= opaque_opcode((Opcode)shape.opcode);
        other_opaque |= opaque_opcode((Opcode)shape.opcode) && !PyHirCfg__handler_opcode((Opcode)shape.opcode);
        if(shape.opcode == OP_GUARD_RANGE_LOOP && cfg.range_guards < UINT16_MAX) ++cfg.range_guards;
        if(shape.opcode == OP_GUARD_RESUME && cfg.resume_guards < UINT16_MAX) ++cfg.resume_guards;
        if(flow.has_fallthrough && !merge_depth(cfg.depth, ip + 1, (int64_t)current + flow.fall_effect,
                                               n, work, &work_len, error, ip)) return false;
        if(flow.has_branch) {
            if(!merge_depth(cfg.depth, flow.target, (int64_t)current + flow.branch_effect,
                            n, work, &work_len, error, ip)) return false;
            cfg.leader[flow.target] = 1;
            if(flow.has_fallthrough) cfg.leader[ip + 1] = 1;
        }
        if(needs_canonical_stack((Opcode)shape.opcode, &flow) && current > cfg.max_canonical_stack)
            cfg.max_canonical_stack = current;
    }
    /* Blocks are spans, not duplicated instructions. The synthetic end block
     * preserves the legacy lowering's handling of branches to the end. */
    for(int32_t ip = 0; ip <= n; ++ip) {
        if(cfg.depth[ip] == PY_HIR_DEPTH_UNKNOWN || (!cfg.leader[ip] && ip != n)) continue;
        ++cfg.block_count;
        if(cfg.depth[ip] > cfg.max_canonical_stack) cfg.max_canonical_stack = cfg.depth[ip];
    }
    cfg.blocks = FrontendArena__calloc(arena, (size_t)cfg.block_count, sizeof(*cfg.blocks));
    BlockFacts inline_facts[32];
    BlockFacts* facts;
    if(cfg.block_count <= 32) {
        facts = inline_facts;
        memset(facts, 0, (size_t)cfg.block_count * sizeof(*facts));
    } else facts = FrontendArena__calloc(scratch, (size_t)cfg.block_count, sizeof(*facts));
    if(cfg.blocks == NULL || facts == NULL)
        return fail(error, PY_HIR_CFG_OOM, -1, "out of memory allocating HIR blocks");
    int32_t id = -1;
    for(int32_t ip = 0; ip <= n; ++ip) {
        if(cfg.depth[ip] == PY_HIR_DEPTH_UNKNOWN) continue;
        if(cfg.leader[ip] || ip == n) {
            PyHirBlock* block = &cfg.blocks[++id];
            work[ip] = id;
            block->start = ip;
            block->end = ip;
            block->parameter_count = cfg.depth[ip];
            facts[id].keep = UINT64_MAX;
        }
        if(ip == n) break;
        PyHirBlock* block = &cfg.blocks[id];
        block->end = ip + 1;
        PyHirSourceHeader shape = source_shape(co, source, ip);
        facts[id].gen = transfer_bound(&shape, facts[id].gen);
        facts[id].keep = transfer_bound(&shape, facts[id].keep);
    }
    for(int32_t i = 0; i < cfg.block_count; ++i) {
        PyHirBlock* block = &cfg.blocks[i];
        if(block->start == n) continue;
        const int32_t last = block->end - 1;
        PyHirFlow flow;
        if(!PyHirCfg__op_flow(&cfg, last, &flow))
            return fail(error, PY_HIR_CFG_INVALID, last, "invalid HIR block terminator");
        if(flow.has_fallthrough)
            block->successors[block->successor_count++] = (PyHirEdge){work[last + 1], PY_HIR_EDGE_FALLTHROUGH};
        if(flow.has_branch)
            block->successors[block->successor_count++] = (PyHirEdge){work[flow.target],
                source_shape(co, source, last).opcode == OP_BEGIN_TRY ? PY_HIR_EDGE_HANDLER_ENTRY : PY_HIR_EDGE_BRANCH};
    }
    cfg.opaque_control = opaque ? 2 : 1;
    cfg.handlers_only = cfg.has_handlers && !other_opaque;
    if(TINYPY_HIR_VERIFY && !PyHirCfg__verify(&cfg)) return fail(error, PY_HIR_CFG_INVALID, -1, "HIR CFG verification failed");
    /* A handler can observe a deletion at any point in its try body. Until
     * exceptional edges are modeled per effect, retain the original safe
     * conservative behavior: no definite binding facts in such functions. */
    if(!(cfg.has_handlers && has_delete_fast)) solve_bound(&cfg, facts, work, entry_bound, source);
    *out = cfg;
    return true;
}

/* Worklists and transfer facts are dead as soon as the CFG is published. */
static bool build_cfg(PyHirCfg* out, FrontendArena* arena, const CodeObject* co,
                      uint64_t entry_bound, const PyHirSourceOp* source, PyHirCfgError* error) {
    FrontendArena scratch = {.minimum_capacity = 1024};
    bool ok = build_cfg_impl(out, arena, &scratch, co, entry_bound, source, error);
    FrontendArena__destroy(&scratch);
    return ok;
}

bool PyHirCfg__build(PyHirCfg* out, FrontendArena* arena, const CodeObject* co,
                     uint64_t entry_bound, PyHirCfgError* error) {
    return build_cfg(out, arena, co, entry_bound, NULL, error);
}

bool PyHirCfg__build_source(PyHirCfg* out, FrontendArena* arena, const CodeObject* co,
                           uint64_t entry_bound, const PyHirSourceOp* source,
                           int32_t count, PyHirCfgError* error) {
    if(!PyHirSource__matches(co, source, count)) {
        if(out) *out = (PyHirCfg){0};
        return fail(error, PY_HIR_CFG_INVALID, -1, "source HIR does not match compatibility projection");
    }
    return build_cfg(out, arena, co, entry_bound, source, error);
}

bool PyHirCfg__verify(const PyHirCfg* cfg) {
    if(cfg == NULL || cfg->source == NULL || cfg->block_count <= 0 || cfg->blocks == NULL ||
       cfg->depth == NULL || cfg->leader == NULL || cfg->bound_reads == NULL ||
       cfg->max_stack < 0 || cfg->max_canonical_stack < 0 || cfg->max_canonical_stack > cfg->max_stack)
        return false;
    const int32_t n = cfg->source->source_words.length;
    if(n < 0 || n == INT32_MAX || cfg->block_count > n + 1 || cfg->blocks[0].start != 0 || cfg->depth[0] != 0)
        return false;

    if(n != 0 && cfg->source->source_words.data == NULL) return false;
    int32_t previous_end = 0;
    for(int32_t i = 0; i < cfg->block_count; ++i) {
        const PyHirBlock* block = &cfg->blocks[i];
        if(block->start < previous_end || block->start > n || block->end < block->start || block->end > n ||
           block->parameter_count < 0 || block->parameter_count != cfg->depth[block->start] ||
           block->parameter_count > cfg->max_canonical_stack || block->successor_count > 2) return false;
        for(int32_t ip = previous_end; ip < block->start; ++ip)
            if(cfg->depth[ip] != PY_HIR_DEPTH_UNKNOWN) return false;
        previous_end = block->end;
        if(block->start == n) {
            if(i + 1 != cfg->block_count || block->successor_count != 0) return false;
            continue;
        }
        if(block->start == block->end || !cfg->leader[block->start]) return false;
        PyHirFlow flow;
        const int32_t last = block->end - 1;
        for(int32_t ip = block->start; ip < block->end; ++ip) {
            if(cfg->depth[ip] < 0 || cfg->depth[ip] > cfg->max_stack || (ip != block->start && cfg->leader[ip]) ||
               !PyHirCfg__flow_at(cfg->source, ip, &flow) || cfg->depth[ip] < flow.required_depth)
                return false;
            if(needs_canonical_stack((Opcode)PyHirSource__header(cfg->source, ip).opcode, &flow) && cfg->depth[ip] > cfg->max_canonical_stack)
                return false;
            if(ip != last && (!flow.has_fallthrough || flow.has_branch || flow.terminal ||
                             cfg->depth[ip + 1] != (int64_t)cfg->depth[ip] + flow.fall_effect)) return false;
        }
        if(block->successor_count != (unsigned)flow.has_fallthrough + (unsigned)flow.has_branch) return false;
        for(uint8_t j = 0; j < block->successor_count; ++j) {
            const PyHirEdge edge = block->successors[j];
            if(edge.block < 0 || edge.block >= cfg->block_count) return false;
            const PyHirBlock* target = &cfg->blocks[edge.block];
            const bool fall = flow.has_fallthrough && j == 0;
            if(fall) {
                if(edge.kind != PY_HIR_EDGE_FALLTHROUGH || target->start != last + 1 ||
                   target->parameter_count != (int64_t)cfg->depth[last] + flow.fall_effect) return false;
            } else {
                if(edge.kind != (PyHirSource__header(cfg->source, last).opcode == OP_BEGIN_TRY ? PY_HIR_EDGE_HANDLER_ENTRY : PY_HIR_EDGE_BRANCH) ||
                   target->start != flow.target || target->parameter_count != (int64_t)cfg->depth[last] + flow.branch_effect)
                    return false;
            }
        }
    }
    for(int32_t ip = previous_end; ip < n; ++ip)
        if(cfg->depth[ip] != PY_HIR_DEPTH_UNKNOWN) return false;
    if((cfg->depth[n] != PY_HIR_DEPTH_UNKNOWN) != (cfg->blocks[cfg->block_count - 1].start == n)) return false;
    return true;
}
