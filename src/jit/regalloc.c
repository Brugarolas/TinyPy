#include "tinypy/jit/regalloc.h"

#include "tinypy/compiler/arena.h"
#include "tinypy/jit/scratch.h"

#include <float.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct MovePair {
    JitVRegId dst;
    JitVRegId src;
} MovePair;

typedef struct Liveness {
    uint32_t block_count;
    uint32_t vreg_count;
    uint32_t words;
    uint64_t* use;
    uint64_t* def;
    uint64_t* in;
    uint64_t* out;
} Liveness;

typedef struct ColorGraph {
    uint32_t n;
    uint32_t words;
    uint64_t* adjacency;
    bool* allocatable;
    uint8_t* reg_class; /* JitVRegClass: only values of one class compete for registers */
    bool* crosses_call;
    uint64_t* allowed;
    double* cost;
    uint32_t* parent;
    int32_t* color;
    bool* spilled;
    FrontendArena* arena;
    c11_vector moves; /* MovePair, arena-backed */
    uint32_t edge_count;
    uint32_t* neighbors; /* color_graph: active neighbor roots, by node (scratch) */
    /* node_degree of a root, valid while degree_epoch[r] == epoch: degrees only
     * change when groups merge (merge_roots starts a new epoch), so the
     * coalescing tests, which mostly refuse, stop recounting them. */
    uint32_t* degree_value;
    uint32_t* degree_epoch;
    uint32_t epoch;
} ColorGraph;

/* A set of node ids cleared in O(1): a node is in it when its stamp is the
 * current generation (the scratch rows the degree counts used to memset). */
typedef struct Marks {
    uint32_t* stamp;
    uint32_t gen;
    uint32_t n;
} Marks;

static bool marks_init(Marks* m, FrontendArena* arena, uint32_t n) {
    m->stamp = FrontendArena__calloc(arena, n == 0u ? 1u : n, sizeof(uint32_t));
    m->gen = 0u;
    m->n = n;
    return m->stamp != NULL;
}

static void marks_clear(Marks* m) {
    if(++m->gen == 0u) { /* wrapped: every stale stamp must read as absent */
        memset(m->stamp, 0, sizeof(uint32_t) * m->n);
        m->gen = 1u;
    }
}

/* Adds `i`; true when it was already there. */
static bool marks_add(Marks* m, uint32_t i) {
    if(m->stamp[i] == m->gen) return true;
    m->stamp[i] = m->gen;
    return false;
}

typedef struct Replacement {
    JitVRegId original;
    JitLirOperand temp;
    bool loaded;
    bool stored;
} Replacement;

static bool failf(char* error, uint32_t error_size, const char* fmt, ...) {
    if(error != NULL && error_size != 0u) {
        va_list args;
        va_start(args, fmt);
        vsnprintf(error, error_size, fmt, args);
        va_end(args);
        error[error_size - 1u] = '\0';
    }
    return false;
}

static JitImmediate imm_zero(void) {
    JitImmediate imm;
    memset(&imm, 0, sizeof(imm));
    return imm;
}

static uint32_t popcount64(uint64_t value) {
    uint32_t count = 0u;
    while(value != 0u) {
        value &= value - 1u;
        count++;
    }
    return count;
}

static uint32_t ctz64(uint64_t value) {
    uint32_t n = 0u;
    while((value & 1u) == 0u) {
        value >>= 1u;
        n++;
    }
    return n;
}

void jit_graph_color_config_init(JitGraphColorConfig* config) {
    if(config == NULL) return;
    config->gpr_scratch_count = 8;
    config->gpr_saved_count = 4;
    config->fpr_scratch_count = 8;
    config->fpr_saved_count = 4;
    config->reserved_gpr_scratch = 0;
    config->reserved_gpr_saved = 0;
    config->reserved_fpr_scratch = 0;
    config->reserved_fpr_saved = 0;
    config->tvalue_size = 32u;
    config->tvalue_alignment = 8u;
    config->stack_alignment = 16u;
    config->max_spill_rounds = 8u;
    config->enable_coalescing = true;
}

void jit_regalloc_result_init(JitRegAllocResult* result) {
    if(result == NULL) return;
    c11_vector__ctor(&result->locations, sizeof(JitLocation));
    memset(&result->stats, 0, sizeof(result->stats));
    result->scratch = NULL;
}

void jit_regalloc_result_use_scratch(JitRegAllocResult* result, FrontendArena* scratch) {
    if(result->locations.data != NULL)
        c11__abort("register allocation scratch must be set before allocating locations");
    result->scratch = scratch;
}

void jit_regalloc_result_destroy(JitRegAllocResult* result) {
    if(result == NULL) return;
    if(result->scratch == NULL) c11_vector__dtor(&result->locations);
    memset(result, 0, sizeof(*result));
}

static void ensure_location_count(JitRegAllocResult* result, uint32_t count) {
    while((uint32_t)result->locations.length < count) {
        JitLocation loc;
        memset(&loc, 0, sizeof(loc));
        loc.kind = JIT_LOCATION_NONE;
        loc.preg.bank = JIT_PHYS_NONE;
        loc.stack_slot = JIT_INVALID_STACK_SLOT;
        jit_scratch_push(JitLocation, result->scratch, &result->locations, loc);
    }
}

static bool allocatable_vreg(const JitLirFunction* lir, JitVRegId id) {
    if(id >= (JitVRegId)lir->vregs.length) return false;
    const JitVReg* vreg = c11__at(JitVReg, &lir->vregs, id);
    if(vreg->force_stack) return false;
    return vreg->reg_class == JIT_VREG_GPR || vreg->reg_class == JIT_VREG_FPR;
}

static bool operand_allocatable(const JitLirFunction* lir, JitLirOperand operand) {
    return operand.kind == JIT_LIR_OPERAND_VREG && allocatable_vreg(lir, operand.as.vreg);
}

static uint64_t* row(uint64_t* base, uint32_t words, uint32_t index) {
    return base + (size_t)words * index;
}

static const uint64_t* row_const(const uint64_t* base, uint32_t words, uint32_t index) {
    return base + (size_t)words * index;
}

static void bitset_set(uint64_t* bits, uint32_t bit) {
    bits[bit >> 6] |= UINT64_C(1) << (bit & 63u);
}

static void bitset_clear(uint64_t* bits, uint32_t bit) {
    bits[bit >> 6] &= ~(UINT64_C(1) << (bit & 63u));
}

static bool bitset_test(const uint64_t* bits, uint32_t bit) {
    return (bits[bit >> 6] & (UINT64_C(1) << (bit & 63u))) != 0u;
}

static bool bitset_equal(const uint64_t* a, const uint64_t* b, uint32_t words) {
    return memcmp(a, b, sizeof(uint64_t) * words) == 0;
}

static void bitset_copy(uint64_t* dst, const uint64_t* src, uint32_t words) {
    memcpy(dst, src, sizeof(uint64_t) * words);
}

static void bitset_or(uint64_t* dst, const uint64_t* src, uint32_t words) {
    for(uint32_t i = 0; i < words; i++) dst[i] |= src[i];
}

static void bitset_andnot(uint64_t* dst, const uint64_t* remove, uint32_t words) {
    for(uint32_t i = 0; i < words; i++) dst[i] &= ~remove[i];
}

static bool liveness_init(Liveness* live, FrontendArena* arena, uint32_t blocks, uint32_t vregs) {
    memset(live, 0, sizeof(*live));
    live->block_count = blocks;
    live->vreg_count = vregs;
    live->words = (vregs + 63u) / 64u;
    if(live->words == 0u || blocks == 0u) return true;
    size_t count = (size_t)blocks * live->words;
    if(count > SIZE_MAX / (4u * sizeof(uint64_t))) {
        memset(live, 0, sizeof(*live));
        return false;
    }
    uint64_t* storage = FrontendArena__calloc(arena, count * 4u, sizeof(uint64_t));
    if(storage == NULL) {
        memset(live, 0, sizeof(*live));
        return false;
    }
    live->use = storage;
    live->def = storage + count;
    live->in = storage + count * 2u;
    live->out = storage + count * 3u;
    return true;
}

static void add_block_use(const JitLirFunction* lir,
                          uint64_t* use,
                          const uint64_t* def,
                          JitLirOperand operand) {
    if(!operand_allocatable(lir, operand)) return;
    JitVRegId id = operand.as.vreg;
    if(!bitset_test(def, id)) bitset_set(use, id);
}

static void add_block_def(const JitLirFunction* lir, uint64_t* def, JitLirOperand operand) {
    if(!operand_allocatable(lir, operand)) return;
    bitset_set(def, operand.as.vreg);
}

static void visit_state_operands(const JitLirFunction* lir,
                                 JitLirStateId state_id,
                                 void (*visit)(const JitLirFunction*, void*, JitLirOperand),
                                 void* ctx) {
    if(state_id == JIT_INVALID_LIR_STATE || state_id >= (JitLirStateId)lir->states.length) return;
    const JitLirState* state = c11__at(JitLirState, &lir->states, state_id);
    const JitLirOperand* locals = jit_lir_state_locals(lir, state);
    const JitLirOperand* stack = jit_lir_state_stack(lir, state);
    for(uint32_t i = 0; i < state->locals.count; i++) visit(lir, ctx, locals[i]);
    for(uint32_t i = 0; i < state->stack.count; i++) visit(lir, ctx, stack[i]);
}

typedef struct BlockUseCtx {
    uint64_t* use;
    const uint64_t* def;
} BlockUseCtx;

static void state_block_use(const JitLirFunction* lir, void* opaque, JitLirOperand operand) {
    BlockUseCtx* ctx = opaque;
    add_block_use(lir, ctx->use, ctx->def, operand);
}

static bool build_liveness(JitLirFunction* lir, FrontendArena* arena, Liveness* live) {
    uint32_t blocks = (uint32_t)lir->blocks.length;
    uint32_t vregs = (uint32_t)lir->vregs.length;
    if(!liveness_init(live, arena, blocks, vregs)) return false;
    if(live->words == 0u) return true;

    c11__foreach(JitVReg, &lir->vregs, vreg) vreg->spill_weight = 0.0;

    c11__foreach(JitLirBlock, &lir->blocks, block) {
        uint64_t* use = row(live->use, live->words, block->id);
        uint64_t* def = row(live->def, live->words, block->id);
        double weight = block->frequency == 0u ? 1.0 : (double)block->frequency;
        c11__foreach(JitLirInst, &block->insts, inst) {
            if(inst->removed || inst->op == JIT_LIR_NOP) continue;
            const JitLirOperand* uses = jit_lir_inst_uses(lir, inst);
            const JitLirOperand* defs = jit_lir_inst_defs(lir, inst);
            for(uint32_t i = 0; i < inst->uses.count; i++) {
                add_block_use(lir, use, def, uses[i]);
                if(operand_allocatable(lir, uses[i])) {
                    c11__at(JitVReg, &lir->vregs, uses[i].as.vreg)->spill_weight += weight;
                    /* Re-spilling a reload/store temporary cannot reduce the
                     * pressure at its instruction. Prefer an original value. */
                    if(inst->op == JIT_LIR_SPILL_STORE)
                        c11__at(JitVReg, &lir->vregs, uses[i].as.vreg)->spill_weight += 1.0e12;
                }
            }
            BlockUseCtx state_ctx = {use, def};
            visit_state_operands(lir, inst->state, state_block_use, &state_ctx);
            /* A value a resume state names is read only by the exit's stub,
             * from a register or a stack slot alike: it weighs next to
             * nothing here (what its spill costs is the store at its
             * definition, counted below). At a quarter of the block's
             * frequency per guard, an object held for the exits of an inner
             * loop (two words, a dozen guards) outweighed the loop's own
             * counters, which were spilled in its place. */
            if(inst->state != JIT_INVALID_LIR_STATE && inst->state < (JitLirStateId)lir->states.length) {
                const JitLirState* state = c11__at(JitLirState, &lir->states, inst->state);
                const JitLirOperand* locals = jit_lir_state_locals(lir, state);
                const JitLirOperand* stack = jit_lir_state_stack(lir, state);
                for(uint32_t i = 0; i < state->locals.count; i++) {
                    if(operand_allocatable(lir, locals[i]))
                        c11__at(JitVReg, &lir->vregs, locals[i].as.vreg)->spill_weight += weight * 0.02;
                }
                for(uint32_t i = 0; i < state->stack.count; i++) {
                    if(operand_allocatable(lir, stack[i]))
                        c11__at(JitVReg, &lir->vregs, stack[i].as.vreg)->spill_weight += weight * 0.02;
                }
            }
            for(uint32_t i = 0; i < inst->defs.count; i++) {
                add_block_def(lir, def, defs[i]);
                if(operand_allocatable(lir, defs[i])) {
                    c11__at(JitVReg, &lir->vregs, defs[i].as.vreg)->spill_weight += weight * 0.5;
                    if(inst->op == JIT_LIR_SPILL_LOAD)
                        c11__at(JitVReg, &lir->vregs, defs[i].as.vreg)->spill_weight += 1.0e12;
                }
            }
        }
    }

    uint64_t* scratch = FrontendArena__alloc(arena, sizeof(uint64_t) * live->words * 2u);
    if(scratch == NULL) {
        memset(live, 0, sizeof(*live));
        return false;
    }
    uint64_t* new_in = scratch + live->words;

    bool changed;
    do {
        changed = false;
        for(int bi = (int)blocks - 1; bi >= 0; bi--) {
            const JitLirBlock* block = c11__at(JitLirBlock, &lir->blocks, bi);
            uint64_t* out = row(live->out, live->words, (uint32_t)bi);
            uint64_t* in = row(live->in, live->words, (uint32_t)bi);
            memset(scratch, 0, sizeof(uint64_t) * live->words);
            c11__foreach(JitLirBlockId, &block->successors, succ) {
                if(*succ < blocks) bitset_or(scratch, row_const(live->in, live->words, *succ), live->words);
            }
            if(!bitset_equal(out, scratch, live->words)) {
                bitset_copy(out, scratch, live->words);
                changed = true;
            }
            bitset_copy(new_in, out, live->words);
            bitset_andnot(new_in, row_const(live->def, live->words, (uint32_t)bi), live->words);
            bitset_or(new_in, row_const(live->use, live->words, (uint32_t)bi), live->words);
            if(!bitset_equal(in, new_in, live->words)) {
                bitset_copy(in, new_in, live->words);
                changed = true;
            }
        }
    } while(changed);

    return true;
}

static bool graph_init(ColorGraph* graph, FrontendArena* arena, uint32_t n) {
    memset(graph, 0, sizeof(*graph));
    graph->n = n;
    graph->words = (n + 63u) / 64u;
    graph->arena = arena;
    c11_vector__ctor(&graph->moves, sizeof(MovePair));
    size_t matrix_words = (size_t)n * graph->words;
    if(graph->words != 0u && matrix_words / graph->words != n) return false;
    if(matrix_words != 0u) graph->adjacency = FrontendArena__calloc(arena, matrix_words, sizeof(uint64_t));
    graph->allocatable = FrontendArena__calloc(arena, n == 0u ? 1u : n, sizeof(bool));
    graph->reg_class = FrontendArena__calloc(arena, n == 0u ? 1u : n, sizeof(uint8_t));
    graph->crosses_call = FrontendArena__calloc(arena, n == 0u ? 1u : n, sizeof(bool));
    graph->allowed = FrontendArena__calloc(arena, n == 0u ? 1u : n, sizeof(uint64_t));
    graph->cost = FrontendArena__calloc(arena, n == 0u ? 1u : n, sizeof(double));
    graph->parent = FrontendArena__alloc(arena, sizeof(uint32_t) * (n == 0u ? 1u : n));
    graph->color = FrontendArena__alloc(arena, sizeof(int32_t) * (n == 0u ? 1u : n));
    graph->spilled = FrontendArena__calloc(arena, n == 0u ? 1u : n, sizeof(bool));
    graph->degree_value = FrontendArena__alloc(arena, sizeof(uint32_t) * (n == 0u ? 1u : n));
    graph->degree_epoch = FrontendArena__calloc(arena, n == 0u ? 1u : n, sizeof(uint32_t));
    graph->epoch = 1u;
    if((matrix_words != 0u && graph->adjacency == NULL) || graph->allocatable == NULL || graph->reg_class == NULL ||
       graph->crosses_call == NULL || graph->allowed == NULL || graph->cost == NULL ||
       graph->parent == NULL || graph->color == NULL || graph->spilled == NULL || graph->degree_value == NULL ||
       graph->degree_epoch == NULL) {
        return false;
    }
    for(uint32_t i = 0; i < n; i++) {
        graph->parent[i] = i;
        graph->color[i] = -1;
    }
    return true;
}


static uint32_t find_root(ColorGraph* graph, uint32_t node) {
    uint32_t root = node;
    while(graph->parent[root] != root) root = graph->parent[root];
    while(graph->parent[node] != node) {
        uint32_t next = graph->parent[node];
        graph->parent[node] = root;
        node = next;
    }
    return root;
}

static bool graph_has_edge(const ColorGraph* graph, uint32_t a, uint32_t b) {
    if(a == b || graph->words == 0u) return false;
    return bitset_test(row_const(graph->adjacency, graph->words, a), b);
}

/* Values of different classes (GPR, FPR) never share a register: colors are
 * numbered per bank, so an edge between them would only make one bank's
 * colors look taken by the other's values (spilling integers next to live
 * floats with free GPRs left). */
static void graph_add_edge(ColorGraph* graph, uint32_t a, uint32_t b) {
    if(a == b || a >= graph->n || b >= graph->n) return;
    if(graph->reg_class[a] != graph->reg_class[b]) return;
    if(graph_has_edge(graph, a, b)) return;
    bitset_set(row(graph->adjacency, graph->words, a), b);
    bitset_set(row(graph->adjacency, graph->words, b), a);
    graph->edge_count++;
}

static void mark_live_crosses_call(ColorGraph* graph, const uint64_t* live) {
    for(uint32_t w = 0; w < graph->words; w++) {
        uint64_t bits = live[w];
        while(bits != 0u) {
            uint32_t bit = ctz64(bits);
            uint32_t id = (w << 6) + bit;
            if(id < graph->n && graph->allocatable[id]) graph->crosses_call[id] = true;
            bits &= bits - 1u;
        }
    }
}

static void add_state_to_live(const JitLirFunction* lir,
                              JitLirStateId state_id,
                              uint64_t* live,
                              const ColorGraph* graph) {
    if(state_id == JIT_INVALID_LIR_STATE || state_id >= (JitLirStateId)lir->states.length) return;
    const JitLirState* state = c11__at(JitLirState, &lir->states, state_id);
    const JitLirOperand* locals = jit_lir_state_locals(lir, state);
    const JitLirOperand* stack = jit_lir_state_stack(lir, state);
    for(uint32_t i = 0; i < state->locals.count; i++) {
        if(locals[i].kind == JIT_LIR_OPERAND_VREG && locals[i].as.vreg < graph->n &&
           graph->allocatable[locals[i].as.vreg])
            bitset_set(live, locals[i].as.vreg);
    }
    for(uint32_t i = 0; i < state->stack.count; i++) {
        if(stack[i].kind == JIT_LIR_OPERAND_VREG && stack[i].as.vreg < graph->n &&
           graph->allocatable[stack[i].as.vreg])
            bitset_set(live, stack[i].as.vreg);
    }
}

static bool build_interference(JitLirFunction* lir,
                               const JitGraphColorConfig* config,
                               const Liveness* live,
                               FrontendArena* arena,
                               ColorGraph* graph,
                               JitRegAllocStats* stats) {
    if(!graph_init(graph, arena, (uint32_t)lir->vregs.length)) return false;
    for(uint32_t i = 0; i < graph->n; i++) {
        const JitVReg* vreg = c11__at(JitVReg, &lir->vregs, i);
        graph->allocatable[i] = allocatable_vreg(lir, i);
        graph->reg_class[i] = (uint8_t)vreg->reg_class;
        graph->cost[i] = vreg->spill_weight <= 0.0 ? 0.001 : vreg->spill_weight;
    }

    uint64_t* current = graph->words == 0u ? NULL : FrontendArena__alloc(arena, sizeof(uint64_t) * graph->words);
    if(graph->words != 0u && current == NULL) return false;

    for(int bi = lir->blocks.length - 1; bi >= 0; bi--) {
        const JitLirBlock* block = c11__at(JitLirBlock, &lir->blocks, bi);
        if(graph->words != 0u)
            bitset_copy(current, row_const(live->out, live->words, block->id), graph->words);
        for(int ii = block->insts.length - 1; ii >= 0; ii--) {
            const JitLirInst* inst = c11__at(JitLirInst, &block->insts, ii);
            if(inst->removed || inst->op == JIT_LIR_NOP) continue;

            const JitLirOperand* defs = jit_lir_inst_defs(lir, inst);
            const JitLirOperand* uses = jit_lir_inst_uses(lir, inst);

            if((inst->flags & JIT_LIR_FLAG_CALL) != 0u) {
                /* Call results are born after the call and need not survive it. */
                for(uint32_t i = 0; i < inst->defs.count; i++) {
                    if(operand_allocatable(lir, defs[i]))
                        bitset_clear(current, defs[i].as.vreg);
                }
                /* A call that can still fail after returning leaves through its
                 * resume state: those values must survive the call too. */
                if((inst->flags & JIT_LIR_FLAG_RAISE) != 0u) add_state_to_live(lir, inst->state, current, graph);
                mark_live_crosses_call(graph, current);
            }

            /* A guard can leave after the instruction has written its result
             * (e.g. an overflowing add): resume-state values must survive the
             * definition, so they interfere with it. Except the first operand
             * of a RESTORABLE instruction kept alive by the state alone: its
             * exit recomputes it from the result. */
            JitVRegId restorable = JIT_INVALID_VREG;
            if((inst->flags & JIT_LIR_FLAG_RESTORABLE) != 0u && inst->defs.count == 1u && inst->uses.count == 2u &&
               operand_allocatable(lir, uses[0]) && operand_allocatable(lir, defs[0]) &&
               !bitset_test(current, uses[0].as.vreg))
                restorable = uses[0].as.vreg;
            add_state_to_live(lir, inst->state, current, graph);

            /* Multiple results are simultaneously live after the instruction. */
            for(uint32_t i = 0; i < inst->defs.count; i++) {
                if(!operand_allocatable(lir, defs[i])) continue;
                for(uint32_t j = i + 1u; j < inst->defs.count; j++) {
                    if(operand_allocatable(lir, defs[j])) graph_add_edge(graph, defs[i].as.vreg, defs[j].as.vreg);
                }
            }

            JitVRegId copy_src = JIT_INVALID_VREG;
            JitVRegId copy_dst = JIT_INVALID_VREG;
            if(inst->op == JIT_LIR_COPY && inst->defs.count == 1u && inst->uses.count == 1u &&
               operand_allocatable(lir, defs[0]) && operand_allocatable(lir, uses[0]) &&
               c11__at(JitVReg, &lir->vregs, defs[0].as.vreg)->reg_class ==
                   c11__at(JitVReg, &lir->vregs, uses[0].as.vreg)->reg_class) {
                copy_dst = defs[0].as.vreg;
                copy_src = uses[0].as.vreg;
                MovePair pair = {copy_dst, copy_src};
                FrontendArena__push(MovePair, graph->arena, &graph->moves, pair);
            }

            for(uint32_t i = 0; i < inst->defs.count; i++) {
                if(!operand_allocatable(lir, defs[i])) continue;
                JitVRegId def = defs[i].as.vreg;
                for(uint32_t w = 0; w < graph->words; w++) {
                    uint64_t bits = current[w];
                    while(bits != 0u) {
                        uint32_t bit = ctz64(bits);
                        JitVRegId other = (w << 6) + bit;
                        if(other < graph->n && graph->allocatable[other] &&
                           !(def == copy_dst && other == copy_src) && other != restorable)
                            graph_add_edge(graph, def, other);
                        bits &= bits - 1u;
                    }
                }
            }

            for(uint32_t i = 0; i < inst->defs.count; i++) {
                if(operand_allocatable(lir, defs[i])) bitset_clear(current, defs[i].as.vreg);
            }
            for(uint32_t i = 0; i < inst->uses.count; i++) {
                if(operand_allocatable(lir, uses[i])) bitset_set(current, uses[i].as.vreg);
            }
            add_state_to_live(lir, inst->state, current, graph);
        }
    }

    uint32_t gs = config->gpr_scratch_count;
    uint32_t gv = config->gpr_saved_count;
    uint32_t fs = config->fpr_scratch_count;
    uint32_t fv = config->fpr_saved_count;
    uint64_t gpr_scratch = 0u;
    uint64_t gpr_saved = 0u;
    uint64_t fpr_scratch = 0u;
    uint64_t fpr_saved = 0u;
    for(uint32_t i = config->reserved_gpr_scratch; i < gs; i++) gpr_scratch |= UINT64_C(1) << i;
    for(uint32_t i = config->reserved_gpr_saved; i < gv; i++) gpr_saved |= UINT64_C(1) << (gs + i);
    for(uint32_t i = config->reserved_fpr_scratch; i < fs; i++) fpr_scratch |= UINT64_C(1) << i;
    for(uint32_t i = config->reserved_fpr_saved; i < fv; i++) fpr_saved |= UINT64_C(1) << (fs + i);

    for(uint32_t i = 0; i < graph->n; i++) {
        if(!graph->allocatable[i]) continue;
        const JitVReg* vreg = c11__at(JitVReg, &lir->vregs, i);
        if(vreg->reg_class == JIT_VREG_GPR)
            graph->allowed[i] = graph->crosses_call[i] ? gpr_saved : (gpr_scratch | gpr_saved);
        else
            graph->allowed[i] = graph->crosses_call[i] ? fpr_saved : (fpr_scratch | fpr_saved);
    }

    stats->interference_edges += graph->edge_count;
    stats->move_pairs += (uint32_t)graph->moves.length;
    return true;
}

static bool groups_interfere(ColorGraph* graph, uint32_t a, uint32_t b) {
    a = find_root(graph, a);
    b = find_root(graph, b);
    if(a == b) return false;
    const uint64_t* adj = row_const(graph->adjacency, graph->words, a);
    for(uint32_t w = 0; w < graph->words; w++) {
        uint64_t bits = adj[w];
        while(bits != 0u) {
            uint32_t bit = ctz64(bits);
            uint32_t n = (w << 6) + bit;
            if(n < graph->n && find_root(graph, n) == b) return true;
            bits &= bits - 1u;
        }
    }
    return false;
}

static uint32_t union_degree(ColorGraph* graph, uint32_t a, uint32_t b, Marks* seen) {
    marks_clear(seen);
    uint32_t count = 0u;
    uint32_t roots[2] = {find_root(graph, a), find_root(graph, b)};
    for(uint32_t r = 0; r < 2u; r++) {
        const uint64_t* adj = row_const(graph->adjacency, graph->words, roots[r]);
        for(uint32_t w = 0; w < graph->words; w++) {
            uint64_t bits = adj[w];
            while(bits != 0u) {
                uint32_t bit = ctz64(bits);
                uint32_t n = (w << 6) + bit;
                if(n < graph->n) {
                    uint32_t nr = find_root(graph, n);
                    if(nr != roots[0] && nr != roots[1] && graph->allocatable[nr] && !marks_add(seen, nr)) count++;
                }
                bits &= bits - 1u;
            }
        }
    }
    return count;
}

static void merge_roots(ColorGraph* graph, uint32_t a, uint32_t b) {
    a = find_root(graph, a);
    b = find_root(graph, b);
    if(a == b) return;
    if(++graph->epoch == 0u) { /* wrapped: no cached degree may look current */
        memset(graph->degree_epoch, 0, sizeof(uint32_t) * graph->n);
        graph->epoch = 1u;
    }
    graph->parent[b] = a;
    graph->allowed[a] &= graph->allowed[b];
    graph->cost[a] += graph->cost[b];
    graph->crosses_call[a] = graph->crosses_call[a] || graph->crosses_call[b];
    uint64_t* arow = row(graph->adjacency, graph->words, a);
    const uint64_t* brow = row_const(graph->adjacency, graph->words, b);
    bitset_or(arow, brow, graph->words);
    bitset_clear(arow, a);
    bitset_clear(arow, b);
}

/* Distinct allocatable neighbor groups of root `r`. */
static uint32_t node_degree(ColorGraph* graph, uint32_t r, Marks* seen) {
    if(graph->degree_epoch[r] == graph->epoch) return graph->degree_value[r];
    marks_clear(seen);
    uint32_t count = 0u;
    const uint64_t* adj = row_const(graph->adjacency, graph->words, r);
    for(uint32_t w = 0; w < graph->words; w++) {
        uint64_t bits = adj[w];
        while(bits != 0u) {
            uint32_t bit = ctz64(bits);
            uint32_t n = (w << 6) + bit;
            if(n < graph->n) {
                uint32_t nr = find_root(graph, n);
                if(nr != r && graph->allocatable[nr] && !marks_add(seen, nr)) count++;
            }
            bits &= bits - 1u;
        }
    }
    graph->degree_value[r] = count;
    graph->degree_epoch[r] = graph->epoch;
    return count;
}

/* Briggs: the merged node has fewer than k neighbors of significant degree
 * (>= k), so it still colors. `seen` and `seen2` are scratch rows. */
static bool briggs_ok(ColorGraph* graph, uint32_t a, uint32_t b, uint32_t k, Marks* seen, Marks* seen2) {
    marks_clear(seen);
    uint32_t significant = 0u;
    uint32_t roots[2] = {a, b};
    for(uint32_t r = 0; r < 2u && significant < k; r++) {
        const uint64_t* adj = row_const(graph->adjacency, graph->words, roots[r]);
        for(uint32_t w = 0; w < graph->words && significant < k; w++) {
            uint64_t bits = adj[w];
            while(bits != 0u && significant < k) {
                uint32_t bit = ctz64(bits);
                uint32_t n = (w << 6) + bit;
                if(n < graph->n) {
                    uint32_t nr = find_root(graph, n);
                    if(nr != a && nr != b && graph->allocatable[nr] && !marks_add(seen, nr)) {
                        /* Its degree once a and b are one node: a neighbor of both counts them once. */
                        uint32_t d = node_degree(graph, nr, seen2);
                        if(graph_has_edge(graph, nr, a) && graph_has_edge(graph, nr, b)) d--;
                        if(d >= k) significant++;
                    }
                }
                bits &= bits - 1u;
            }
        }
    }
    return significant < k;
}

/* George: every neighbor of `x` already interferes with `y` or has fewer than
 * k neighbors, so merging x into y adds no coloring difficulty. */
static bool george_ok(ColorGraph* graph, uint32_t x, uint32_t y, uint32_t k, Marks* seen, Marks* seen2) {
    marks_clear(seen);
    const uint64_t* adj = row_const(graph->adjacency, graph->words, x);
    for(uint32_t w = 0; w < graph->words; w++) {
        uint64_t bits = adj[w];
        while(bits != 0u) {
            uint32_t bit = ctz64(bits);
            uint32_t n = (w << 6) + bit;
            if(n < graph->n) {
                uint32_t nr = find_root(graph, n);
                if(nr != x && nr != y && graph->allocatable[nr] && !marks_add(seen, nr) && !graph_has_edge(graph, nr, y) &&
                   node_degree(graph, nr, seen2) >= k)
                    return false;
            }
            bits &= bits - 1u;
        }
    }
    return true;
}

static bool coalesce_graph(JitLirFunction* lir,
                           ColorGraph* graph,
                           JitRegAllocStats* stats,
                           bool enabled) {
    if(!enabled || graph->n == 0u) return true;
    Marks marks, marks2;
    if(!marks_init(&marks, graph->arena, graph->n) || !marks_init(&marks2, graph->arena, graph->n)) return false;
    Marks* seen = &marks;
    Marks* seen2 = &marks2;
    /* Conservative coalescing: a pair merges when Briggs' or George's test
     * says the result still colors. Pairs refused on one pass may pass once
     * others merged (their neighbors are then shared), so go round again. */
    bool changed;
    do {
        changed = false;
        c11__foreach(MovePair, &graph->moves, move) {
            uint32_t a = find_root(graph, move->dst);
            uint32_t b = find_root(graph, move->src);
            if(a == b || !graph->allocatable[a] || !graph->allocatable[b]) continue;
            const JitVReg* va = c11__at(JitVReg, &lir->vregs, a);
            const JitVReg* vb = c11__at(JitVReg, &lir->vregs, b);
            if(va->reg_class != vb->reg_class || groups_interfere(graph, a, b)) continue;
            uint64_t common = graph->allowed[a] & graph->allowed[b];
            uint32_t k = popcount64(common);
            if(k == 0u) continue;
            if(union_degree(graph, a, b, seen) >= k && !briggs_ok(graph, a, b, k, seen, seen2) &&
               !george_ok(graph, a, b, k, seen, seen2) && !george_ok(graph, b, a, k, seen, seen2))
                continue;
            merge_roots(graph, a, b);
            stats->coalesced_pairs++;
            changed = true;
        }
    } while(changed);
    return true;
}

/*
 * Spilled values joined by a copy share one stack slot when they do not
 * interfere: the copy then moves nothing and rewrite_spills drops it.
 * Conservative coalescing refuses pairs that might not color; for pairs that
 * did not color anyway there is nothing to lose, and each one left apart is a
 * load and a store on that edge (a loop's phis spilled as a group were a
 * stack-to-stack shuffle on every backedge).
 */
static void coalesce_spilled(JitLirFunction* lir, ColorGraph* graph, JitRegAllocStats* stats) {
    bool changed;
    do {
        changed = false;
        c11__foreach(MovePair, &graph->moves, move) {
            const uint32_t a = find_root(graph, move->dst);
            const uint32_t b = find_root(graph, move->src);
            if(a == b || !graph->allocatable[a] || !graph->allocatable[b] || !graph->spilled[a] || !graph->spilled[b])
                continue;
            if(c11__at(JitVReg, &lir->vregs, a)->reg_class != c11__at(JitVReg, &lir->vregs, b)->reg_class ||
               groups_interfere(graph, a, b))
                continue;
            merge_roots(graph, a, b);
            stats->coalesced_pairs++;
            changed = true;
        }
    } while(changed);
}

static int32_t preferred_move_color(ColorGraph* graph, uint32_t root_id, uint64_t available) {
    c11__foreach(MovePair, &graph->moves, move) {
        uint32_t a = find_root(graph, move->dst);
        uint32_t b = find_root(graph, move->src);
        uint32_t other;
        if(a == root_id)
            other = b;
        else if(b == root_id)
            other = a;
        else
            continue;
        if(other < graph->n && graph->color[other] >= 0) {
            uint32_t color = (uint32_t)graph->color[other];
            if(color < 64u && (available & (UINT64_C(1) << color)) != 0u) return (int32_t)color;
        }
    }
    return -1;
}

static bool color_graph(ColorGraph* graph) {
    if(graph->n == 0u) return true;
    bool* active = FrontendArena__calloc(graph->arena, graph->n, sizeof(bool));
    uint32_t* stack = FrontendArena__alloc(graph->arena, sizeof(uint32_t) * graph->n);
    uint32_t* degree = FrontendArena__calloc(graph->arena, graph->n, sizeof(uint32_t));
    uint32_t* first = FrontendArena__calloc(graph->arena, graph->n + 1u, sizeof(uint32_t));
    Marks marks;
    uint32_t stack_length = 0u;
    if(active == NULL || stack == NULL || degree == NULL || first == NULL || !marks_init(&marks, graph->arena, graph->n))
        return false;
    Marks* seen = &marks;

    uint32_t remaining = 0u;
    for(uint32_t i = 0; i < graph->n; i++) {
        if(graph->allocatable[i] && find_root(graph, i) == i) {
            active[i] = true;
            remaining++;
        }
    }
    /* The distinct active neighbor groups of every active root, once: removing
     * a node only lowers its neighbors' degrees (roots no longer change), so
     * the simplify loop keeps them exactly instead of recounting every node
     * at every step (cubic in the values of a large region). */
    uint32_t total = 0u;
    for(uint32_t pass = 0; pass < 2u; pass++) {
        uint32_t* list = pass == 0u ? NULL : FrontendArena__alloc(graph->arena, sizeof(uint32_t) * (total == 0u ? 1u : total));
        if(pass == 1u && list == NULL) return false;
        uint32_t at = 0u;
        for(uint32_t i = 0; i < graph->n; i++) {
            if(pass == 0u) first[i] = total;
            if(!active[i]) continue;
            marks_clear(seen);
            const uint64_t* adj = row_const(graph->adjacency, graph->words, i);
            for(uint32_t w = 0; w < graph->words; w++) {
                uint64_t bits = adj[w];
                while(bits != 0u) {
                    const uint32_t n = (w << 6) + ctz64(bits);
                    bits &= bits - 1u;
                    if(n >= graph->n) continue;
                    const uint32_t nr = find_root(graph, n);
                    if(nr == i || !active[nr] || marks_add(seen, nr)) continue;
                    if(pass == 0u) total++;
                    else list[at++] = nr;
                }
            }
        }
        if(pass == 0u) {
            first[graph->n] = total;
            for(uint32_t i = 0; i < graph->n; i++) degree[i] = first[i + 1u] - first[i];
        } else {
            graph->neighbors = list;
        }
    }

    while(remaining != 0u) {
        int32_t chosen = -1;
        for(uint32_t i = 0; i < graph->n; i++) {
            if(!active[i]) continue;
            uint32_t k = popcount64(graph->allowed[i]);
            if(k != 0u && degree[i] < k) {
                chosen = (int32_t)i;
                break;
            }
        }
        if(chosen < 0) {
            double best = DBL_MAX;
            for(uint32_t i = 0; i < graph->n; i++) {
                if(!active[i]) continue;
                double score = graph->allowed[i] == 0u ? -1.0 : graph->cost[i] / (double)(degree[i] + 1u);
                if(score < best) {
                    best = score;
                    chosen = (int32_t)i;
                }
            }
        }
        if(chosen < 0) break;
        uint32_t node = (uint32_t)chosen;
        stack[stack_length++] = node;
        active[node] = false;
        remaining--;
        for(uint32_t e = first[node]; e < first[node + 1u]; e++)
            if(active[graph->neighbors[e]]) degree[graph->neighbors[e]]--;
    }

    for(int si = (int)stack_length - 1; si >= 0; si--) {
        uint32_t node = stack[si];
        uint64_t available = graph->allowed[node];
        marks_clear(seen);
        const uint64_t* adj = row_const(graph->adjacency, graph->words, node);
        for(uint32_t w = 0; w < graph->words; w++) {
            uint64_t bits = adj[w];
            while(bits != 0u) {
                uint32_t bit = ctz64(bits);
                uint32_t n = (w << 6) + bit;
                if(n < graph->n) {
                    uint32_t nr = find_root(graph, n);
                    if(nr != node && !marks_add(seen, nr)) {
                        if(graph->color[nr] >= 0) {
                            uint32_t color = (uint32_t)graph->color[nr];
                            if(color < 64u) available &= ~(UINT64_C(1) << color);
                        }
                    }
                }
                bits &= bits - 1u;
            }
        }
        if(available == 0u) {
            graph->spilled[node] = true;
            continue;
        }
        int32_t preferred = preferred_move_color(graph, node, available);
        uint32_t color = preferred >= 0 ? (uint32_t)preferred : ctz64(available);
        graph->color[node] = (int32_t)color;
    }

    for(uint32_t i = 0; i < graph->n; i++) {
        if(!graph->allocatable[i]) continue;
        uint32_t root_id = find_root(graph, i);
        graph->color[i] = graph->color[root_id];
        graph->spilled[i] = graph->spilled[root_id];
    }

    return true;
}

static JitPhysReg color_to_reg(const JitGraphColorConfig* config,
                               JitVRegClass cls,
                               uint32_t color) {
    JitPhysReg preg;
    preg.bank = JIT_PHYS_NONE;
    preg.index = 0;
    if(cls == JIT_VREG_GPR) {
        if(color < config->gpr_scratch_count) {
            preg.bank = JIT_PHYS_GPR_SCRATCH;
            preg.index = (uint16_t)color;
        } else {
            preg.bank = JIT_PHYS_GPR_SAVED;
            preg.index = (uint16_t)(color - config->gpr_scratch_count);
        }
    } else if(cls == JIT_VREG_FPR) {
        if(color < config->fpr_scratch_count) {
            preg.bank = JIT_PHYS_FPR_SCRATCH;
            preg.index = (uint16_t)color;
        } else {
            preg.bank = JIT_PHYS_FPR_SAVED;
            preg.index = (uint16_t)(color - config->fpr_scratch_count);
        }
    }
    return preg;
}

static bool validate_config(const JitGraphColorConfig* config,
                            char* error,
                            uint32_t error_size) {
    if(config->gpr_scratch_count + config->gpr_saved_count > 64u ||
       config->fpr_scratch_count + config->fpr_saved_count > 64u)
        return failf(error, error_size, "graph-color allocator supports at most 64 colors per register class");
    if(config->reserved_gpr_scratch > config->gpr_scratch_count ||
       config->reserved_gpr_saved > config->gpr_saved_count ||
       config->reserved_fpr_scratch > config->fpr_scratch_count ||
       config->reserved_fpr_saved > config->fpr_saved_count)
        return failf(error, error_size, "reserved register count exceeds available register count");
    if(config->tvalue_size == 0u || config->tvalue_alignment == 0u || config->stack_alignment == 0u)
        return failf(error, error_size, "stack/value sizes and alignments must be non-zero");
    return true;
}

static void assign_value_homes(JitLirFunction* lir,
                               const JitGraphColorConfig* config,
                               JitRegAllocResult* result) {
    ensure_location_count(result, (uint32_t)lir->vregs.length);
    for(uint32_t i = 0; i < (uint32_t)lir->vregs.length; i++) {
        JitVReg* vreg = c11__at(JitVReg, &lir->vregs, i);
        if(vreg->reg_class != JIT_VREG_VALUE) continue;
        JitLocation* loc = c11__at(JitLocation, &result->locations, i);
        if(loc->kind != JIT_LOCATION_NONE) continue;
        JitStackSlotId slot = jit_lir_new_stack_slot(lir,
                                                     config->tvalue_size,
                                                     config->tvalue_alignment,
                                                     JIT_STACK_SLOT_VALUE_HOME);
        loc->kind = JIT_LOCATION_STACK;
        loc->stack_slot = slot;
        loc->preg.bank = JIT_PHYS_NONE;
        vreg->force_stack = true;
        result->stats.value_homes++;
    }
}

static JitLirInst make_inst(JitLirFunction* lir,
                            JitLirOpcode op,
                            const JitLirOperand* defs,
                            uint32_t def_count,
                            const JitLirOperand* uses,
                            uint32_t use_count,
                            const JitLirInst* model) {
    JitLirInst inst;
    memset(&inst, 0, sizeof(inst));
    inst.op = op;
    inst.defs = jit_lir_append_operands(lir, defs, def_count);
    inst.uses = jit_lir_append_operands(lir, uses, use_count);
    if(model != NULL) {
        inst.imm = model->imm;
        inst.aux = model->aux;
        inst.aux2 = model->aux2;
        inst.aux3 = model->aux3;
        inst.flags = model->flags;
        inst.target = model->target;
        inst.target2 = model->target2;
        inst.state = model->state;
        inst.source = model->source;
    } else {
        inst.imm = imm_zero();
        inst.target = JIT_INVALID_LIR_BLOCK;
        inst.target2 = JIT_INVALID_LIR_BLOCK;
        inst.state = JIT_INVALID_LIR_STATE;
        inst.source = (JitSourceLocation){-1, -1};
    }
    return inst;
}

static Replacement* find_replacement(Replacement* replacements,
                                     uint32_t count,
                                     JitVRegId original) {
    for(uint32_t i = 0; i < count; i++) {
        if(replacements[i].original == original) return &replacements[i];
    }
    return NULL;
}

static bool rewrite_spills(JitLirFunction* lir,
                           const bool* spilled,
                           const JitStackSlotId* slots,
                           JitRegAllocResult* result) {
    /* Long-lived LIR arena (or heap when NULL); independent from the short-lived scratch arenas below. */
    FrontendArena* lir_arena = lir->use_scratch ? &lir->scratch : NULL;
    /* One scratch arena for all blocks, emptied per block. */
    FrontendArena scratch = {0};
    scratch.minimum_capacity = 2048;
    for(uint32_t bi = 0; bi < (uint32_t)lir->blocks.length; bi++) {
        JitLirBlock* block = c11__at(JitLirBlock, &lir->blocks, bi);
        c11_vector new_insts;
        c11_vector__ctor(&new_insts, sizeof(JitLirInst));
        /* Room for the block plus a few spill loads/stores (operands and vregs
         * are appended to the same arena in between, so growth would copy). */
        const int expected = block->insts.length + block->insts.length / 4 + 4;
        if(lir_arena != NULL) FrontendArena__reserve(lir_arena, &new_insts, expected);
        else c11_vector__reserve(&new_insts, expected);

        uint32_t max_defs = 0u;
        uint32_t max_uses = 0u;
        for(int ii = 0; ii < block->insts.length; ii++) {
            const JitLirInst* scan = c11__at(JitLirInst, &block->insts, ii);
            if(scan->defs.count > max_defs) max_defs = scan->defs.count;
            if(scan->uses.count > max_uses) max_uses = scan->uses.count;
        }
        FrontendArena__reset(&scratch);
        JitLirOperand* defs = FrontendArena__alloc(&scratch, sizeof(JitLirOperand) * max_defs);
        JitLirOperand* uses = FrontendArena__alloc(&scratch, sizeof(JitLirOperand) * max_uses);
        Replacement* replacements =
            FrontendArena__alloc(&scratch, sizeof(Replacement) * ((size_t)max_defs + max_uses));
        if(defs == NULL || uses == NULL || replacements == NULL) {
            FrontendArena__destroy(&scratch);
            if(lir_arena == NULL) c11_vector__dtor(&new_insts);
            return false;
        }

        for(int ii = 0; ii < block->insts.length; ii++) {
            const JitLirInst* old = c11__at(JitLirInst, &block->insts, ii);
            if(old->removed || old->op == JIT_LIR_NOP) {
                jit_scratch_push(JitLirInst, lir_arena, &new_insts, *old);
                continue;
            }
            const JitLirOperand* old_defs = jit_lir_inst_defs(lir, old);
            const JitLirOperand* old_uses = jit_lir_inst_uses(lir, old);
            /* A copy between two values spilled to the same slot (coalesce_spilled). */
            if(old->op == JIT_LIR_COPY && old->defs.count == 1u && old->uses.count == 1u &&
               old->state == JIT_INVALID_LIR_STATE && old_defs[0].kind == JIT_LIR_OPERAND_VREG &&
               old_uses[0].kind == JIT_LIR_OPERAND_VREG && old_defs[0].as.vreg < (JitVRegId)lir->vregs.length &&
               old_uses[0].as.vreg < (JitVRegId)lir->vregs.length && spilled[old_defs[0].as.vreg] &&
               spilled[old_uses[0].as.vreg] && slots[old_defs[0].as.vreg] == slots[old_uses[0].as.vreg])
                continue;
            if(old->defs.count != 0u) memcpy(defs, old_defs, sizeof(JitLirOperand) * old->defs.count);
            if(old->uses.count != 0u) memcpy(uses, old_uses, sizeof(JitLirOperand) * old->uses.count);
            uint32_t replacement_count = 0u;

            for(uint32_t ui = 0; ui < old->uses.count; ui++) {
                if(uses[ui].kind != JIT_LIR_OPERAND_VREG || uses[ui].as.vreg >= (JitVRegId)lir->vregs.length ||
                   !spilled[uses[ui].as.vreg])
                    continue;
                JitVRegId original = uses[ui].as.vreg;
                Replacement* replacement = find_replacement(replacements, replacement_count, original);
                if(replacement == NULL) {
                    const JitVReg* vreg = c11__at(JitVReg, &lir->vregs, original);
                    const JitVRegClass reg_class = vreg->reg_class;
                    const JitTypeInfo value_type = vreg->type;
                    /* The vector may reallocate when a new vreg is appended. */
                    JitVRegId temp_id = jit_lir_new_vreg(lir,
                                                         reg_class,
                                                         value_type,
                                                         JIT_INVALID_VALUE);
                    Replacement fresh;
                    fresh.original = original;
                    fresh.temp = jit_lir_vreg(temp_id, value_type);
                    fresh.loaded = false;
                    fresh.stored = false;
                    replacements[replacement_count++] = fresh;
                    replacement = &replacements[replacement_count - 1u];
                }
                if(!replacement->loaded) {
                    JitLirOperand load_use = jit_lir_stack(slots[original], replacement->temp.type);
                    JitLirInst load = make_inst(lir,
                                                JIT_LIR_SPILL_LOAD,
                                                &replacement->temp,
                                                1,
                                                &load_use,
                                                1,
                                                old);
                    load.flags = JIT_LIR_FLAG_NONE;
                    load.state = JIT_INVALID_LIR_STATE;
                    jit_scratch_push(JitLirInst, lir_arena, &new_insts, load);
                    replacement->loaded = true;
                    result->stats.spill_loads++;
                }
                uses[ui] = replacement->temp;
            }

            for(uint32_t di = 0; di < old->defs.count; di++) {
                if(defs[di].kind != JIT_LIR_OPERAND_VREG || defs[di].as.vreg >= (JitVRegId)lir->vregs.length ||
                   !spilled[defs[di].as.vreg])
                    continue;
                JitVRegId original = defs[di].as.vreg;
                Replacement* replacement = find_replacement(replacements, replacement_count, original);
                if(replacement == NULL) {
                    const JitVReg* vreg = c11__at(JitVReg, &lir->vregs, original);
                    const JitVRegClass reg_class = vreg->reg_class;
                    const JitTypeInfo value_type = vreg->type;
                    /* The vector may reallocate when a new vreg is appended. */
                    JitVRegId temp_id = jit_lir_new_vreg(lir,
                                                         reg_class,
                                                         value_type,
                                                         JIT_INVALID_VALUE);
                    Replacement fresh;
                    fresh.original = original;
                    fresh.temp = jit_lir_vreg(temp_id, value_type);
                    fresh.loaded = false;
                    fresh.stored = false;
                    replacements[replacement_count++] = fresh;
                    replacement = &replacements[replacement_count - 1u];
                }
                defs[di] = replacement->temp;
                replacement->stored = true;
            }

            JitLirInst rewritten = make_inst(lir,
                                             old->op,
                                             defs,
                                             old->defs.count,
                                             uses,
                                             old->uses.count,
                                             old);
            jit_scratch_push(JitLirInst, lir_arena, &new_insts, rewritten);

            for(uint32_t ri = 0; ri < replacement_count; ri++) {
                Replacement* replacement = &replacements[ri];
                if(!replacement->stored) continue;
                JitLirOperand store_uses[2] = {
                    jit_lir_stack(slots[replacement->original], replacement->temp.type),
                    replacement->temp,
                };
                JitLirInst store = make_inst(lir,
                                             JIT_LIR_SPILL_STORE,
                                             NULL,
                                             0,
                                             store_uses,
                                             2,
                                             old);
                store.flags = JIT_LIR_FLAG_NONE;
                store.state = JIT_INVALID_LIR_STATE;
                jit_scratch_push(JitLirInst, lir_arena, &new_insts, store);
                result->stats.spill_stores++;
            }

        }
        if(lir_arena == NULL) c11_vector__dtor(&block->insts);
        block->insts = new_insts;
    }
    FrontendArena__destroy(&scratch);
    return true;
}

static bool assign_spill_slots(JitLirFunction* lir,
                               ColorGraph* graph,
                               JitRegAllocResult* result,
                               FrontendArena* arena,
                               bool** out_spilled,
                               JitStackSlotId** out_slots,
                               uint32_t* out_count) {
    uint32_t n = graph->n;
    bool* spilled = FrontendArena__calloc(arena, n == 0u ? 1u : n, sizeof(bool));
    JitStackSlotId* slots = FrontendArena__alloc(arena, sizeof(JitStackSlotId) * (n == 0u ? 1u : n));
    if(spilled == NULL || slots == NULL) return false;
    for(uint32_t i = 0; i < n; i++) slots[i] = JIT_INVALID_STACK_SLOT;
    ensure_location_count(result, (uint32_t)lir->vregs.length);

    uint32_t spill_count = 0u;
    for(uint32_t root_id = 0; root_id < n; root_id++) {
        if(find_root(graph, root_id) != root_id || !graph->spilled[root_id]) continue;
        JitStackSlotId slot = jit_lir_new_stack_slot(lir, 8u, 8u, JIT_STACK_SLOT_SPILL);
        for(uint32_t i = 0; i < n; i++) {
            if(!graph->allocatable[i] || find_root(graph, i) != root_id) continue;
            spilled[i] = true;
            slots[i] = slot;
            JitVReg* vreg = c11__at(JitVReg, &lir->vregs, i);
            vreg->force_stack = true;
            JitLocation* loc = c11__at(JitLocation, &result->locations, i);
            loc->kind = JIT_LOCATION_STACK;
            loc->stack_slot = slot;
            loc->preg.bank = JIT_PHYS_NONE;
            spill_count++;
        }
    }
    *out_spilled = spilled;
    *out_slots = slots;
    *out_count = spill_count;
    return true;
}

static void assign_register_locations(JitLirFunction* lir,
                                      const JitGraphColorConfig* config,
                                      ColorGraph* graph,
                                      JitRegAllocResult* result) {
    ensure_location_count(result, (uint32_t)lir->vregs.length);
    for(uint32_t i = 0; i < (uint32_t)lir->vregs.length && i < graph->n; i++) {
        if(!graph->allocatable[i] || graph->color[i] < 0) continue;
        JitLocation* loc = c11__at(JitLocation, &result->locations, i);
        if(loc->kind == JIT_LOCATION_STACK) continue;
        const JitVReg* vreg = c11__at(JitVReg, &lir->vregs, i);
        loc->kind = JIT_LOCATION_REGISTER;
        loc->preg = color_to_reg(config, vreg->reg_class, (uint32_t)graph->color[i]);
        loc->stack_slot = JIT_INVALID_STACK_SLOT;
    }
}

bool jit_graph_color_allocate(JitLirFunction* lir,
                              const JitGraphColorConfig* config_in,
                              JitRegAllocResult* result,
                              char* error,
                              uint32_t error_size) {
    if(lir == NULL || result == NULL)
        return failf(error, error_size, "LIR and result must be non-NULL");
    JitGraphColorConfig defaults;
    jit_graph_color_config_init(&defaults);
    const JitGraphColorConfig* config = config_in == NULL ? &defaults : config_in;
    if(!validate_config(config, error, error_size)) return false;

    c11_vector__clear(&result->locations);
    memset(&result->stats, 0, sizeof(result->stats));
    result->stats.initial_vregs = (uint32_t)lir->vregs.length;
    lir->tvalue_size = config->tvalue_size;
    lir->stack_alignment = config->stack_alignment;
    assign_value_homes(lir, config, result);

    uint32_t max_rounds = config->max_spill_rounds == 0u ? 1u : config->max_spill_rounds;
    for(uint32_t round = 0; round <= max_rounds; round++) {
        jit_lir_rebuild_cfg(lir);
        FrontendArena graph_arena = {0};
        ColorGraph graph;
        {
            Liveness live;
            if(!build_liveness(lir, &graph_arena, &live)) {
                FrontendArena__destroy(&graph_arena);
                return failf(error, error_size, "out of memory building LIR liveness");
            }
            bool ok = build_interference(lir, config, &live, &graph_arena, &graph, &result->stats);
            if(!ok) {
                FrontendArena__destroy(&graph_arena);
                return failf(error, error_size, "out of memory building interference graph");
            }
        }

        if(!coalesce_graph(lir, &graph, &result->stats, config->enable_coalescing)) {
            FrontendArena__destroy(&graph_arena);
            return failf(error, error_size, "out of memory coalescing interference graph");
        }
        if(!color_graph(&graph)) {
            FrontendArena__destroy(&graph_arena);
            return failf(error, error_size, "out of memory coloring interference graph");
        }

        if(config->enable_coalescing) coalesce_spilled(lir, &graph, &result->stats);
        bool any_spill = false;
        for(uint32_t i = 0; i < graph.n; i++) {
            if(graph.allocatable[i] && graph.spilled[i]) {
                any_spill = true;
                break;
            }
        }
        if(!any_spill) {
            assign_register_locations(lir, config, &graph, result);
            FrontendArena__destroy(&graph_arena);
            break;
        }
        if(round == max_rounds) {
            FrontendArena__destroy(&graph_arena);
            return failf(error,
                         error_size,
                         "register allocation still spills after %u rewrite rounds",
                         max_rounds);
        }

        bool* spilled = NULL;
        JitStackSlotId* slots = NULL;
        uint32_t spill_count = 0u;
        FrontendArena spill_arena = {0};
        if(!assign_spill_slots(lir, &graph, result, &spill_arena, &spilled, &slots, &spill_count)) {
            FrontendArena__destroy(&spill_arena);
            FrontendArena__destroy(&graph_arena);
            return failf(error, error_size, "out of memory assigning spill slots");
        }
        FrontendArena__destroy(&graph_arena);
        result->stats.spill_rounds++;
        result->stats.spilled_vregs += spill_count;
        bool rewritten = rewrite_spills(lir, spilled, slots, result);
        FrontendArena__destroy(&spill_arena);
        if(!rewritten) return failf(error, error_size, "out of memory rewriting spills");
        assign_value_homes(lir, config, result);
    }

    ensure_location_count(result, (uint32_t)lir->vregs.length);
    result->stats.final_vregs = (uint32_t)lir->vregs.length;
    jit_lir_layout_stack(lir);
    result->stats.stack_slots = (uint32_t)lir->stack_slots.length;
    result->stats.stack_bytes = lir->local_stack_size;

    for(uint32_t i = 0; i < (uint32_t)lir->vregs.length; i++) {
        const JitVReg* vreg = c11__at(JitVReg, &lir->vregs, i);
        if(vreg->reg_class == JIT_VREG_NONE) continue;
        const JitLocation* loc = c11__at(JitLocation, &result->locations, i);
        if(loc->kind == JIT_LOCATION_NONE)
            return failf(error, error_size, "allocator left v%u without a physical location", i);
    }

    if(error != NULL && error_size != 0u) error[0] = '\0';
    return true;
}

static bool rewrite_operand(const JitRegAllocResult* result,
                            JitLirOperand* operand,
                            char* error,
                            uint32_t error_size) {
    if(operand->kind != JIT_LIR_OPERAND_VREG) return true;
    if(operand->as.vreg >= (JitVRegId)result->locations.length)
        return failf(error, error_size, "physical rewrite references unknown vreg v%u", operand->as.vreg);
    const JitLocation* loc = c11__at(JitLocation, &result->locations, operand->as.vreg);
    if(loc->kind == JIT_LOCATION_REGISTER) {
        JitTypeInfo type = operand->type;
        *operand = jit_lir_preg(loc->preg.bank, loc->preg.index, type);
        return true;
    }
    if(loc->kind == JIT_LOCATION_STACK) {
        JitTypeInfo type = operand->type;
        *operand = jit_lir_stack(loc->stack_slot, type);
        return true;
    }
    return failf(error, error_size, "vreg v%u has no assigned location", operand->as.vreg);
}

bool jit_regalloc_apply(JitLirFunction* lir,
                        const JitRegAllocResult* result,
                        char* error,
                        uint32_t error_size) {
    if(lir == NULL || result == NULL)
        return failf(error, error_size, "LIR and allocation result must be non-NULL");
    c11__foreach(JitLirOperand, &lir->operands, operand) {
        if(!rewrite_operand(result, operand, error, error_size)) return false;
    }
    c11__foreach(JitLirOperand, &lir->state_operands, operand) {
        if(!rewrite_operand(result, operand, error, error_size)) return false;
    }
    c11__foreach(JitLirOperand, &lir->mir_value_map, operand) {
        if(!rewrite_operand(result, operand, error, error_size)) return false;
    }
    c11__foreach(JitLirEdgeCopy, &lir->edge_copies, edge) {
        c11__foreach(JitLirOperand, &edge->dsts, operand) {
            if(!rewrite_operand(result, operand, error, error_size)) return false;
        }
        c11__foreach(JitLirOperand, &edge->srcs, operand) {
            if(!rewrite_operand(result, operand, error, error_size)) return false;
        }
    }
    jit_lir_layout_stack(lir);
    while(jit_lir_peephole(lir)) {
    }
    if(error != NULL && error_size != 0u) error[0] = '\0';
    return true;
}
