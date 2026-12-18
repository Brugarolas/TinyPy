#include "tinypy/compiler/hir_source.h"
#include "tinypy/compiler/hir_opt.h"
#include "tinypy/compiler/arena.h"
#include "tinypy/compiler/hir_ea.h"
#include "tinypy/compiler/hir_locals.h"
#include "tinypy/compiler/hir_gvn.h"
#include "tinypy/compiler/hir_dominance.h"
#include "tinypy/compiler/hir_control.h"
#include "tinypy/compiler/hir.h"

static bool literal(const CodeObject* co, PyHirSourceHeader bc) {
    switch((Opcode)bc.opcode) {
        case OP_LOAD_CONST: return bc.immediate < co->consts.length && co->consts.data;
        case OP_LOAD_SMALL_INT: case OP_LOAD_TRUE: case OP_LOAD_FALSE:
        case OP_LOAD_NONE: case OP_LOAD_ELLIPSIS: return true;
        default: return false;
    }
}

#if !TINYPY_ENABLE_WATCHDOG && (TINYPY_HIR_FRAME_DSE || TINYPY_HIR_LOCAL_PROPAGATION)
static bool scalar_literal(const CodeObject* co, PyHirSourceHeader bc) {
    if(!literal(co, bc)) return false;
    if(bc.opcode == OP_LOAD_CONST) {
        const py_TValue* value = c11__at(py_TValue, &co->consts, bc.immediate);
        return value->type == tp_int || value->type == tp_bool ||
               value->type == tp_float || value->type == tp_NoneType;
    }
    return bc.opcode != OP_LOAD_ELLIPSIS;
}

#endif

static bool same_line(const CodeObject* co, int32_t a, int32_t b) {
    if(a < 0 || b >= co->source_words.length || !co->source_locations.data) return false;

    return PyHirSource__same_location(co, a, b);
}

static bool branch(Opcode op) {
    return op == OP_POP_JUMP_IF_TRUE || op == OP_POP_JUMP_IF_FALSE ||
           op == OP_JUMP_IF_TRUE_OR_POP || op == OP_JUMP_IF_FALSE_OR_POP;
}

static bool shuffle(Opcode op) {
    return op == OP_NO_OP || op == OP_POP_TOP || op == OP_DUP_TOP ||
           op == OP_DUP_TOP_TWO || op == OP_ROT_TWO || op == OP_ROT_THREE;
}

/* A replayable store is an adjacent scalar literal and its sole consumer. */
#if !TINYPY_ENABLE_WATCHDOG && (TINYPY_HIR_FRAME_DSE || TINYPY_HIR_LOCAL_PROPAGATION)
static bool scalar_store(const PyHirCfg* cfg,int32_t ip) {
    const CodeObject* co=cfg->source;
    if(ip<1 || cfg->leader[ip] || co->nlocals<=0 || co->nlocals>64 ||
       PyHirSource__header(co,ip).opcode!=OP_STORE_FAST ||
       PyHirSource__header(co,ip).immediate>=co->nlocals ||
       !scalar_literal(co,PyHirSource__header(co,ip-1))) return false;
    return same_line(co,ip-1,ip);
}
#endif

enum { LOCAL_CAND_DSE=1, LOCAL_CAND_PROP=2 };
static unsigned local_candidates(const PyHirCfg* cfg) {
#if !TINYPY_ENABLE_WATCHDOG && (TINYPY_HIR_FRAME_DSE || TINYPY_HIR_LOCAL_PROPAGATION)
    const CodeObject* co=cfg->source;
    if(co->nlocals<=0 || co->nlocals>64 || !co->source_locations.data) return false;
    uint64_t stores=0, literals=0, repeated=0, tests=0;
    for(int32_t ip=0;ip<co->source_words.length;++ip) {
        if(cfg->depth[ip]==PY_HIR_DEPTH_UNKNOWN) continue;
        PyHirSourceHeader h=PyHirSource__header(co,ip);
        if(h.immediate>=64) continue;
        uint64_t bit=UINT64_C(1)<<h.immediate;
        if(h.opcode==OP_STORE_FAST) {
            repeated |= stores&bit; stores |= bit;
            if(scalar_store(cfg,ip)) literals |= bit;
        } else if(h.opcode==OP_LOAD_FAST && ip+1<co->source_words.length &&
                  PyHirSource__header(co,ip+1).opcode==OP_UNARY_NOT) tests |= bit;
    }
    return (TINYPY_HIR_FRAME_DSE && TINYPY_HIR_DIRECT_LOWER && (literals&repeated) ? LOCAL_CAND_DSE : 0u) |
           (TINYPY_HIR_LOCAL_PROPAGATION && TINYPY_HIR_LOCAL_SSA && (literals&tests) ? LOCAL_CAND_PROP : 0u);
#else
    (void)cfg; return false;
#endif
}

#if TINYPY_HIR_FRAME_DSE && TINYPY_HIR_DIRECT_LOWER && !TINYPY_ENABLE_WATCHDOG
static void plan_dead_stores(const PyHirSsa* s, uint8_t* dead) {
    const PyHirCfg* cfg=s->cfg;
    FrontendArena tmp={.minimum_capacity=1024};
    PyHirDominance dom;
    PyHirFrameLiveness live;
    if(PyHirDom__build(&dom,&tmp,s) && PyHirFrameLiveness__build_fast(&live,&tmp,s,&dom)) {
        for(int32_t b=0;b<cfg->block_count;++b) {
            const PyHirBlock* block=&cfg->blocks[b];
            uint64_t read=0;
            for(int32_t ip=block->start;ip<block->end;++ip) {
                const PyHirSsaOp* op=&s->ops[ip];
                /* A prior LOAD_FAST may still alias the physical slot. Do
                 * not replay a write into it. Edge inputs use canonical slots. */
                if(op->opcode==OP_LOAD_FAST && op->arg<64) read |= UINT64_C(1)<<op->arg;
                if(ip<=block->start || ip+1>=block->end || !scalar_store(cfg,ip) ||
                   op->operand_count!=1 || s->ops[ip-1].result_count!=1 ||
                   s->operands[op->operand_base]!=s->ops[ip-1].result_base) continue;
                uint64_t bit=UINT64_C(1)<<op->arg;
                uint32_t point=PyHirDom__completed(ip);
                if(!(read&bit) && dom.idom[point] && !(live.live[point]&bit)) dead[ip]=1;
            }
        }
    }
    FrontendArena__destroy(&tmp);
}
#endif

#if TINYPY_HIR_LOCAL_PROPAGATION && TINYPY_HIR_LOCAL_SSA && !TINYPY_ENABLE_WATCHDOG
/* Fast-path must analysis. Facts never enter SCCP: guarded NOT retains
 * the original physical local for the interpreter's tracing slow path. */
typedef struct LocalTruth { uint64_t yes,no; } LocalTruth;
static void transfer_truth(const PyHirSsa* s,int32_t ip,LocalTruth* f) {
    const PyHirSsaOp* op=&s->ops[ip];
    Opcode code=(Opcode)op->opcode;
    uint16_t flags=PyHirFrameLiveness__fast_flags(s,ip);
    if(flags&(PY_HIR_OBSERVE_CALLBACK|PY_HIR_OBSERVE_GC|PY_HIR_OBSERVE_FRAME|
              PY_HIR_OBSERVE_SUSPEND)) *f=(LocalTruth){0};
    if((code!=OP_STORE_FAST && code!=OP_DELETE_FAST) || op->arg>=64) return;
    uint64_t bit=UINT64_C(1)<<op->arg;
    f->yes &= ~bit; f->no &= ~bit;
    if(code!=OP_STORE_FAST || !scalar_store(s->cfg,ip) || op->operand_count!=1) return;
    PyHirFact v=PyHirSsa__fact(s,s->operands[op->operand_base]);
    if(!v.defined || !v.types || (v.types&~PY_HIR_T_FAST_TRUTH)) return;
    if(v.truth==PY_HIR_TRUTH_TRUE) f->yes |= bit;
    else if(v.truth==PY_HIR_TRUTH_FALSE) f->no |= bit;
}
static void propagate_locals(const PyHirSsa* s,FrontendArena* a,PyHirRewrite* plan,
                             const uint8_t* live) {
    const PyHirCfg* cfg=s->cfg;
    if(!(local_candidates(cfg)&LOCAL_CAND_PROP)) return;
    size_t n=(size_t)cfg->block_count;
    LocalTruth* in=FrontendArena__calloc(a,n,sizeof(*in));
    uint8_t* seen=FrontendArena__calloc(a,n,1);
    uint8_t* queued=FrontendArena__calloc(a,n,1);
    int32_t* work=FrontendArena__alloc(a,n*sizeof(*work));
    if(!in || !seen || !queued || !work) return;
    uint32_t count=1; work[0]=0; seen[0]=queued[0]=1;
    while(count) {
        int32_t b=work[--count]; queued[b]=0;
        LocalTruth f=in[b];
        const PyHirBlock* block=&cfg->blocks[b];
        for(int32_t ip=block->start;ip<block->end;++ip) transfer_truth(s,ip,&f);
        for(unsigned e=0;e<block->successor_count;++e) {
            int32_t dst=block->successors[e].block;
            /* Retain every structural path, even those SCCP later prunes. */
            LocalTruth v=dst<=b ? (LocalTruth){0} : f;
            if(seen[dst]) { v.yes &= in[dst].yes; v.no &= in[dst].no; }
            if(seen[dst] && v.yes==in[dst].yes && v.no==in[dst].no) continue;
            in[dst]=v; seen[dst]=1;
            if(!queued[dst]) { queued[dst]=1; work[count++]=dst; }
        }
    }
    for(int32_t b=0;b<cfg->block_count;++b) {
        if(!seen[b] || !live[b]) continue;
        LocalTruth f=in[b];
        const PyHirBlock* block=&cfg->blocks[b];
        for(int32_t ip=block->start;ip<block->end;++ip) {
            const PyHirSsaOp* op=&s->ops[ip];
            if(op->opcode==OP_LOAD_FAST && op->arg<64 && ip+1<block->end &&
               s->ops[ip+1].opcode==OP_UNARY_NOT && plan[ip].kind==PY_HIR_KEEP &&
               plan[ip+1].kind==PY_HIR_KEEP && same_line(cfg->source,ip,ip+1) &&
               PyHirCfg__read_bound(cfg,ip)) {
                uint64_t bit=UINT64_C(1)<<op->arg;
                if((f.yes|f.no)&bit) plan[ip+1]=(PyHirRewrite){.kind=PY_HIR_FOLD_LOCAL_BOOL,
                    .inputs=1,.immediate=(int16_t)((f.no&bit)!=0)};
            }
            transfer_truth(s,ip,&f);
        }
    }
}
#endif

/* A direct dynamic producer cannot supply a static tag/value fact. Avoid
 * constructing SSA for the common `x is None` / `if not x` cases unless
 * another operation in the body can actually benefit. This is only a
 * profitability filter; it never provides facts to the optimizer. */
static bool dynamic_producer(Opcode op) {
    return (op >= OP_BINARY_ADD && op <= OP_COMPARE_GE) || op == OP_LOAD_FAST ||
           op == OP_LOAD_GLOBAL || op == OP_LOAD_NAME || op == OP_LOAD_NONLOCAL ||
           op == OP_LOAD_ATTR || op == OP_LOAD_SELF_ATTR || op == OP_LOAD_SUBSCR ||
           op == OP_CALL || op == OP_CALL_VARGS;
}

static bool dynamic_identity(const PyHirCfg* cfg, int32_t ip) {
    const CodeObject* co = cfg->source;

    if(ip < 1 || cfg->leader[ip]) return false;
    if(dynamic_producer((Opcode)PyHirSource__header(co, ip-1).opcode)) return true;
    return ip >= 2 && !cfg->leader[ip-1] && literal(co,PyHirSource__header(co, ip-1)) &&
           dynamic_producer((Opcode)PyHirSource__header(co, ip-2).opcode);
}

bool PyHirOpt__candidate(const PyHirCfg* cfg) {
    const CodeObject* co = cfg->source;
    /* A versioned range loop: SCCP knows its induction value is an int. */
    if(cfg->range_guards) return true;

#if TINYPY_HIR_GLOBAL_EA
    if(PyHirEa__candidate(cfg)) return true;
#endif
    if(PyHirGvn__candidate(cfg) || PyHirLicm__candidate(cfg) || local_candidates(cfg)) return true;
    for(int32_t ip=0; ip<co->source_words.length; ++ip) {
        if(cfg->depth[ip] == PY_HIR_DEPTH_UNKNOWN) continue;
        Opcode op = (Opcode)PyHirSource__header(co, ip).opcode;
#if TINYPY_HIR_LOCAL_SSA
        if(op == OP_LOAD_FAST && ip+1 < co->source_words.length && same_line(co,ip,ip+1) &&
           PyHirSource__header(co, ip+1).opcode == OP_UNARY_NOT) {
            for(int32_t p=ip-1; p>0 && ip-p<=8 && same_line(co,p,ip); --p) {
                if(PyHirSource__header(co, p).opcode == OP_STORE_FAST && PyHirSource__header(co, p).immediate == PyHirSource__header(co, ip).immediate && literal(co,PyHirSource__header(co, p-1))) return true;
            }
        }
#endif
        if(op == OP_IS_OP) {
            if(!dynamic_identity(cfg,ip) ||
               (ip+1 < co->source_words.length && PyHirSource__header(co, ip+1).opcode == OP_POP_TOP)) return true;
            continue;
        }
        if(op == OP_UNARY_INVERT) {
            if(!ip || cfg->leader[ip] || !dynamic_producer((Opcode)PyHirSource__header(co, ip-1).opcode)) return true;
            continue;
        }
        if(op == OP_POP_TOP && ip && literal(co,PyHirSource__header(co, ip-1))) return true;
        if(op != OP_UNARY_NOT && !branch(op)) continue;
        if(ip && !cfg->leader[ip]) {
            Opcode prev = (Opcode)PyHirSource__header(co, ip-1).opcode;
            if(dynamic_producer(prev) ||
               (prev == OP_IS_OP && dynamic_identity(cfg,ip-1) &&
                !(op == OP_UNARY_NOT && ip+1 < co->source_words.length && PyHirSource__header(co, ip+1).opcode == OP_POP_TOP))) continue;
        }
        return true;
    }
    return false;
}

static bool binary_operator(uint16_t op) { return op >= OP_BINARY_ADD && op <= OP_COMPARE_GE; }

static bool removable(const CodeObject* co, const PyHirSsaOp* op, PyHirSourceHeader bc) {
    return op->result_count == 1 && op->effects == 0 &&
           (literal(co, bc) || bc.opcode == OP_UNARY_NOT || bc.opcode == OP_UNARY_INVERT ||
            bc.opcode == OP_IS_OP || binary_operator(bc.opcode));
}

/* Only a real emitted instruction can anchor a source line. A local load may
 * be an alias and a store may retarget an earlier definition, so neither is
 * an anchor. Never move a line event across a potentially observing operation. */
static bool anchor_op(const CodeObject* co, PyHirSourceHeader bc, const PyHirSsaOp* op) {
    return literal(co, bc) || (bc.opcode == OP_RETURN_VALUE && bc.immediate != BC_RETURN_VIRTUAL) ||
           (op->effects == 0 && (bc.opcode == OP_UNARY_NOT || bc.opcode == OP_UNARY_INVERT || bc.opcode == OP_IS_OP));
}

uint32_t PyHirOpt__parameter_count(const PyHirCfg* cfg) {
    uint32_t count = 0;
    for(int32_t b=0; b<cfg->block_count; ++b) count += (uint32_t)cfg->blocks[b].parameter_count;
    return count;
}

static bool executable_edge(const PyHirSsa* s, int32_t b, unsigned e) {
    const PyHirBlock* block = &s->cfg->blocks[b];
    const PyHirSsaOp* last = &s->ops[block->end-1];
    if(!branch((Opcode)last->opcode) || !last->folded_truth) return true;
    bool take = (last->folded_truth == PY_HIR_TRUTH_TRUE) ==
                (last->opcode == OP_POP_JUMP_IF_TRUE || last->opcode == OP_JUMP_IF_TRUE_OR_POP);
    return take == (block->successors[e].kind == PY_HIR_EDGE_BRANCH);
}

static void mark(PyHirValueId id, uint8_t* used, PyHirValueId* work, uint32_t* count) {
    if(!used[id]) {
        used[id] = 1;
        work[(*count)++] = id;
    }
}

static void mark_inputs(const PyHirSsa* s, const PyHirSsaOp* op,
                        uint8_t* used, PyHirValueId* work, uint32_t* count) {
    for(unsigned j=0; j<op->operand_count; ++j)
        mark(s->operands[op->operand_base+j], used, work, count);
}

bool PyHirOpt__plan(const PyHirSsa* s, FrontendArena* scratch,
                    PyHirRewrite* plan, uint8_t* live_blocks, uint8_t* live_params) {
    if(s->opaque_control && (!TINYPY_HIR_SPECIAL_SCCP || !TINYPY_HIR_OPTIMIZE || !s->control)) return false;
    const PyHirCfg* cfg = s->cfg;
#if TINYPY_HIR_VERIFY
    if(s->opaque_control) {
        /* Re-check availability on the expanded program-point graph before
         * any optimization consumes exceptional/resumption state. The
         * structural builder guarantees it; release builds skip the replay. */
        FrontendArena validation={.minimum_capacity=1024};
        PyHirDominance dom;
        bool ok=PyHirDom__build(&dom,&validation,s) && PyHirDom__verify_values(&dom,s);
        FrontendArena__destroy(&validation);
        if(!ok) return false;
    }
#endif
    const CodeObject* co = cfg->source;

    const size_t n = (size_t)co->source_words.length;
    const uint32_t np = PyHirOpt__parameter_count(cfg);
    memset(plan, 0, n*sizeof(*plan));
    uint8_t* used = FrontendArena__calloc(scratch, (size_t)s->value_count+1, 1);
    uint8_t* eligible = FrontendArena__calloc(scratch, n, 1);
    int32_t* blocks = FrontendArena__alloc(scratch, (size_t)cfg->block_count*sizeof(*blocks));
    PyHirValueId* work = FrontendArena__alloc(scratch, ((size_t)s->value_count+1)*sizeof(*work));
    /* Parameter IDs are assigned before all instruction results. Reverse
     * edges point into the existing operand array, with zero as a sentinel. */
    uint32_t* head = FrontendArena__calloc(scratch, (size_t)np+1, sizeof(*head));
    uint32_t* next = FrontendArena__alloc(scratch, (np ? (size_t)s->operand_count+1 : 1)*sizeof(*next));
    uint32_t* owner = FrontendArena__calloc(scratch, (size_t)s->value_count+1, sizeof(*owner));
    if(!used || !eligible || !blocks || !work || !head || !next || !owner) return false;
    PyHirSsa__reachable(s, live_blocks, blocks);
    uint8_t* dead=NULL;
#if TINYPY_HIR_FRAME_DSE && TINYPY_HIR_DIRECT_LOWER && !TINYPY_ENABLE_WATCHDOG
    if(!s->opaque_control && (local_candidates(cfg)&LOCAL_CAND_DSE)) {
        dead=FrontendArena__calloc(scratch,n,1);
        if(dead) plan_dead_stores(s,dead);
    }
#endif
    uint32_t count = 0;
    if(s->opaque_control) {
        /* The emitter still implements a fixed canonical frame ABI. Every
         * parameter and saved operand is a root, even if ordinary SSA has
         * no visible use. Handler-prefix producers are rooted by the normal
         * BEGIN_TRY edge; exceptional slots themselves are fresh values. */
        for(PyHirValueId id=1;id<=np;++id) mark(id,used,work,&count);
        for(uint32_t j=0;j<s->control->resume_operand_count;++j)
            mark(s->control->resume_operands[j],used,work,&count);
    }
    for(int32_t b=0; b<cfg->block_count; ++b) {
        if(!live_blocks[b]) continue;
        const PyHirBlock* block = &cfg->blocks[b];
        const PyHirSsaBlock* sb = &s->blocks[b];
        for(unsigned e=0; e<block->successor_count; ++e) {
            if(!executable_edge(s,b,e)) continue;
            const PyHirSsaEdge* edge = &sb->edges[e];
            PyHirValueId base = s->blocks[block->successors[e].block].parameter_base;
            for(unsigned j=0; j<edge->argument_count; ++j) {
                uint32_t pos = edge->argument_base+j+1u;
                next[pos] = head[base+j];
                head[base+j] = pos;
                /* Dynamic terminators share the canonical operand ABI across
                 * their two successors. Keep those parameters live until
                 * edge-specific parallel copies are available. */
                if(block->successor_count > 1 &&
                   !(branch((Opcode)s->ops[block->end-1].opcode) &&
                     s->ops[block->end-1].folded_truth)) mark(base+j,used,work,&count);
            }
        }
        /* Source anchors are established independently of liveness. A pure
         * definition can disappear only when a later guaranteed instruction
         * on this same line/block remains, with no observing operation in
         * between. The last such definition is kept even if unused. */
        bool anchor = false;
        for(int32_t ip=block->end; ip-- > block->start;) {
            const PyHirSsaOp* op = &s->ops[ip];
            PyHirSourceHeader bc = PyHirSource__header(co, ip);
            if(ip+1 == block->end || !same_line(co,ip,ip+1)) anchor = false;
            PyHirRewrite r = {0};
            if(branch((Opcode)bc.opcode) && op->folded_truth) {
                r.kind = PY_HIR_FOLD_BRANCH;
                r.immediate = op->folded_truth == PY_HIR_TRUTH_TRUE;
            } else if((bc.opcode == OP_UNARY_NOT || bc.opcode == OP_IS_OP) && op->folded_truth) {
                r.kind = PY_HIR_FOLD_BOOL;
                r.immediate = op->folded_truth == PY_HIR_TRUTH_TRUE;
            } else if((bc.opcode == OP_UNARY_INVERT || binary_operator(bc.opcode)) &&
                      op->effects == 0 && op->result_count == 1) {
                /* Dispatch-free arithmetic with a known result (SCCP folds
                 * it with RegVM's wrapping int64 semantics). */
                const PyHirFact f = PyHirSsa__fact(s, op->result_base);
                if(f.exact && f.type == tp_int && f.integer_known &&
                   f.integer >= INT16_MIN && f.integer <= INT16_MAX) {
                    r.kind = PY_HIR_FOLD_I16;
                    r.immediate = (int16_t)f.integer;
                } else if(f.exact && f.type == tp_bool && f.truth && binary_operator(bc.opcode)) {
                    r.kind = PY_HIR_FOLD_BOOL;
                    r.immediate = f.truth == PY_HIR_TRUTH_TRUE;
                }
            }
            if(dead && dead[ip]) r.kind=PY_HIR_DROP_STORE;
            else if(dead && ip+1<block->end && dead[ip+1]) r.kind=PY_HIR_DROP_VALUE;
            else if(anchor && removable(co,op,bc)) eligible[ip] = 1;
            else if(!shuffle((Opcode)bc.opcode)) {
                anchor = r.kind != PY_HIR_KEEP || anchor_op(co,bc,op) ||
                         bc.opcode == OP_JUMP_FORWARD || bc.opcode == OP_LOOP_CONTINUE || bc.opcode == OP_LOOP_BREAK;
            }
            if(!eligible[ip] && r.kind == PY_HIR_KEEP && !shuffle((Opcode)bc.opcode))
                mark_inputs(s,op,used,work,&count);
            r.inputs = (uint8_t)op->operand_count;
            plan[ip] = r;
            for(unsigned j=0; j<op->result_count; ++j) owner[op->result_base+j] = (uint32_t)ip+1u;
        }
    }
    /* Mark-and-sweep over def/use and incoming block arguments. Cycles with
     * no observing use remain dead; each value is visited at most once. */
    while(count) {
        PyHirValueId id = work[--count];
        if(id <= np) {
            for(uint32_t pos=head[id]; pos; pos=next[pos])
                mark(s->operands[pos-1u],used,work,&count);
        } else if(owner[id]) {
            uint32_t ip = owner[id]-1u;
            if(plan[ip].kind == PY_HIR_KEEP) mark_inputs(s,&s->ops[ip],used,work,&count);
        }
    }
    for(size_t ip=0; ip<n; ++ip) {
        if(eligible[ip] && !used[s->ops[ip].result_base]) plan[ip].kind = PY_HIR_DROP_VALUE;
    }
#if TINYPY_HIR_LOCAL_SSA
    /* Local bindings are observable and can be changed even by a reentrant
     * trace callback on the same line. Do not feed their facts into SCCP or
     * prune CFG edges. Only specialize a single NOT, with an explicit slow-
     * path source register encoded in LOAD_BOOL. Its dependencies and all
     * surrounding operations remain exactly as planned by global DCE. */
    if(!s->opaque_control) {
        for(int32_t b=0; b<cfg->block_count; ++b) {
            if(!live_blocks[b]) continue;
            const PyHirBlock* block = &cfg->blocks[b];
            for(int32_t ip=block->start+1; ip<block->end; ++ip) {
                if(PyHirSource__header(co, ip).opcode != OP_UNARY_NOT || plan[ip].kind != PY_HIR_KEEP) continue;
                int32_t rhs = PyHirLocals__literal_source(s,ip-1);
                if(rhs < 0) continue;
                PyHirFact f = PyHirSsa__fact(s, s->ops[rhs].result_base);
                if(!f.defined || !f.truth || !f.types || (f.types & ~PY_HIR_T_FAST_TRUTH)) continue;
                plan[ip] = (PyHirRewrite){.kind=PY_HIR_FOLD_LOCAL_BOOL,.inputs=1,
                    .immediate=(int16_t)(f.truth == PY_HIR_TRUTH_FALSE)};
            }
        }
    }
#endif
#if TINYPY_HIR_LOCAL_PROPAGATION && TINYPY_HIR_LOCAL_SSA && !TINYPY_ENABLE_WATCHDOG
    if(!s->opaque_control) propagate_locals(s,scratch,plan,live_blocks);
#endif
    if(np) memcpy(live_params,used+1,np);
    return true;
}
