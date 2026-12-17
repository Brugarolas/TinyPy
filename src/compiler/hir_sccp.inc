/* Sparse conditional propagation over block arguments. Each SSA definition
 * belongs to its block, and other blocks consume it only via edge arguments.
 * Thus a changed block parameter schedules only its owning block. Edges become
 * executable monotonically; a loop can widen a constant and activate a
 * formerly untaken edge. No optimistic fact is consumed before convergence. */
static bool sccp_branch(Opcode op) {
    return op == OP_POP_JUMP_IF_FALSE || op == OP_POP_JUMP_IF_TRUE ||
           op == OP_JUMP_IF_FALSE_OR_POP || op == OP_JUMP_IF_TRUE_OR_POP;
}

static bool sccp_update(PyHirSsa* s, PyHirValueId id, PyHirFact incoming) {
    if(!incoming.defined) return false;
    PyHirFact dest = PyHirSsa__fact(s, id);
    PyHirFact f = dest.defined ? join(dest, incoming) : incoming;
    if(equal_fact(dest, f)) return false;
    PyHirSsa__set_fact(s, id, f);
    return true;
}

/* Match py_isidentical, not Python equality. No pointer/string/NaN identity
 * assumptions. Exact disjoint tags are necessarily nonidentical. */
static PyHirTruth sccp_identity(PyHirFact a, PyHirFact b, bool invert) {
    bool identical;
    if(a.types && b.types && !(a.types & b.types)) identical = false;
    else if(!a.exact || !b.exact) return PY_HIR_TRUTH_UNKNOWN;
    else if(a.type != b.type) identical = false;
    else if(a.type == tp_NoneType || a.type == tp_ellipsis) identical = true;
    else if(a.type == tp_int && a.integer_known && b.integer_known)
        identical = a.integer == b.integer;
    else if(a.type == tp_bool && a.truth && b.truth) identical = a.truth == b.truth;
    else return PY_HIR_TRUTH_UNKNOWN;
    return identical != invert ? PY_HIR_TRUTH_TRUE : PY_HIR_TRUTH_FALSE;
}

static PyHirFact sccp_evaluate(const PyHirSsa* s, const PyHirSsaOp* op, Bytecode bc) {
    const PyHirValueId* ids = op->operand_count ? s->operands + op->operand_base : NULL;
    switch(bc.op) {
        case OP_UNARY_NOT: {
            PyHirFact a = PyHirSsa__fact(s, ids[0]);
            if(!a.defined) return (PyHirFact){0};
            return exact(tp_bool, a.truth == PY_HIR_TRUTH_TRUE ? PY_HIR_TRUTH_FALSE :
                                  a.truth == PY_HIR_TRUTH_FALSE ? PY_HIR_TRUTH_TRUE : PY_HIR_TRUTH_UNKNOWN);
        }
        case OP_IS_OP: {
            PyHirFact a = PyHirSsa__fact(s, ids[0]), b = PyHirSsa__fact(s, ids[1]);
            if(!a.defined || !b.defined) return (PyHirFact){0};
            return exact(tp_bool, sccp_identity(a, b, bc.arg != 0));
        }
        case OP_UNARY_INVERT: {
            PyHirFact a = PyHirSsa__fact(s, ids[0]);
            if(!a.defined) return (PyHirFact){0};
            /* RegVM has an unconditional exact-int fast path for invert.
             * Arithmetic/negation, by contrast, may dispatch mutable methods. */
            if(a.exact && a.type == tp_int)
                return a.integer_known ? integer_fact(~a.integer) : exact(tp_int, PY_HIR_TRUTH_UNKNOWN);
            break;
        }
        default: break;
    }
    PyHirFact f = literal_fact(s->cfg->source, bc);
    f.defined = 1; /* A dynamic result is lattice TOP, not bottom. */
    return f;
}

static void sccp_enqueue(int32_t id, int32_t* work, uint8_t* queued, int32_t* count) {
    if(!queued[id]) {
        queued[id] = 1;
        work[(*count)++] = id;
    }
}

static bool sccp(PyHirSsa* s, FrontendArena* arena) {
    const PyHirCfg* cfg = s->cfg;

    size_t nb = (size_t)cfg->block_count;
    int32_t inline_work[32];
    uint8_t inline_flags[64];
    int32_t* work = nb <= 32 ? inline_work : FrontendArena__alloc(arena, nb*sizeof(*work));
    uint8_t* flags = nb <= 32 ? inline_flags : FrontendArena__alloc(arena, 2u*nb);
    if(!flags) return false;
    memset(flags, 0, 2u*nb);
    uint8_t* queued = flags;
    uint8_t* active = flags + nb;
    if(!work || !queued || !active) return false;
    int32_t count = 0;
    /* The handler ABI supplies fresh runtime values, not the values at
     * BEGIN_TRY: seed TOP before visiting any block (joins never narrow TOP).
     *
     * Resumption is different. Saved operands stay in registers of the
     * suspended frame, which nothing can write while it is suspended (the
     * emitter even copies local aliases out before suspending), so the
     * resumed value is the saved value itself: its SSA identity and facts
     * survive the suspension. Only a resume target that is a distinct block
     * parameter is conservatively widened. */
    if(s->opaque_control) {
        const PyHirControl* c = s->control;
        const PyHirFact top = {.defined=1};
        if(!c) return false;
        for(int32_t b=0;b<cfg->block_count;++b) {
            const PyHirBlock* block=&cfg->blocks[b];
            for(unsigned e=0;e<block->successor_count;++e) {
                if(block->successors[e].kind!=PY_HIR_EDGE_HANDLER_ENTRY) continue;
                const PyHirSsaEdge* edge=&s->blocks[b].edges[e];
                for(unsigned j=0;j<edge->argument_count;++j)
                    PyHirSsa__set_fact(s,edge->opaque_base+j,top);
            }
        }
        /* Consume the real exceptional/resumption bindings, not merely
         * the registration edge. An exceptional slot reads the canonical
         * frame, never its original producer. */
        uint64_t remaining=32u*((uint64_t)cfg->source->source_words.length+s->operand_count+nb+1u);
        for(int32_t ip=0;ip<cfg->source->source_words.length;++ip) {
            if(!s->ops[ip].present) continue;
            const PyHirControlOp* state=&c->ops[ip];
            for(unsigned k=0;k<2;++k) {
                int32_t depth=k ? state->resume_depth : state->handler_depth;
                if(depth<0) continue;
                if((uint64_t)depth>remaining) return false;
                remaining-=(uint64_t)depth;
                for(int32_t j=0;j<depth;++j) {
                    PyHirStateValue v;
                    if(!PyHirControl__edge_value(c,s,ip,k!=0,
                           (uint32_t)cfg->source->nlocals+(unsigned)j,&v) ||
                       !v.target_operand || v.target_operand>s->value_count) return false;
                    if(!k || v.target_operand!=v.saved_operand) sccp_update(s,v.target_operand,top);
                }
            }
        }
    }
    active[0] = 1;
    sccp_enqueue(0, work, queued, &count);
    /* Charge visits by block size plus edge arguments. On exhaustion use
     * the previous conservative solver, not a partially converged result. */
    uint64_t budget = 32u*((uint64_t)cfg->source->source_words.length + s->operand_count + nb + 1u);
    while(count) {
        int32_t id = work[--count];
        queued[id] = 0;
        const PyHirBlock* b = &cfg->blocks[id];
        const PyHirSsaBlock* sb = &s->blocks[id];
        uint64_t cost = (uint64_t)(b->end-b->start)+1u;
        for(unsigned e=0; e<b->successor_count; ++e) cost += sb->edges[e].argument_count;
        if(cost > budget) return false;
        budget -= cost;
        for(int32_t ip=b->start; ip<b->end; ++ip) {
            PyHirSsaOp* op = &s->ops[ip];
            if(op->result_count == 1) {
                sccp_update(s, op->result_base, sccp_evaluate(s, op, (Bytecode){op->opcode,op->arg}));
            } else {
                /* Multi-result instructions (e.g. unpack/method load) are
                 * dynamic until their own semantic transfer is implemented. */
                for(unsigned j=0; j<op->result_count; ++j)
                    sccp_update(s, op->result_base+j, (PyHirFact){.defined=1});
            }
        }
        PyHirTruth truth = PY_HIR_TRUTH_UNKNOWN;
        bool conditional = false, take = false;
        if(b->start < b->end) {
            const PyHirSsaOp* last = &s->ops[b->end-1];
            conditional = sccp_branch((Opcode)last->opcode);
            if(conditional) {
                PyHirFact cond = PyHirSsa__fact(s, s->operands[last->operand_base]);
                if(!cond.defined) continue;
                truth = (PyHirTruth)cond.truth;
                take = (truth == PY_HIR_TRUTH_TRUE) ==
                       (last->opcode == OP_POP_JUMP_IF_TRUE || last->opcode == OP_JUMP_IF_TRUE_OR_POP);
            }
        }
        for(unsigned e=0; e<b->successor_count; ++e) {
            PyHirEdge edge = b->successors[e];
            if(conditional && truth && take != (edge.kind == PY_HIR_EDGE_BRANCH)) continue;
            bool changed = !active[edge.block];
            active[edge.block] = 1;
            PyHirValueId base = s->blocks[edge.block].parameter_base;
            const PyHirSsaEdge* se = &sb->edges[e];
            for(unsigned j=0; j<se->argument_count; ++j) {
                PyHirFact f = PyHirSsa__fact(s, s->operands[se->argument_base+j]);
                changed |= sccp_update(s, base+j, f);
            }
            if(changed) sccp_enqueue(edge.block, work, queued, &count);
        }
    }
    /* Any bottom in an executable block means we cannot publish this solution. */
    for(int32_t id=0; id<cfg->block_count; ++id) {
        if(!active[id]) continue;
        const PyHirBlock* b = &cfg->blocks[id];
        for(int32_t ip=b->start; ip<b->end; ++ip) {
            const PyHirSsaOp* op = &s->ops[ip];
            for(unsigned j=0; j<op->operand_count; ++j)
                if(!(s->fact_meta[s->operands[op->operand_base+j]] & PY_HIR_FACT_DEFINED)) return false;
            for(unsigned j=0; j<op->result_count; ++j)
                if(!(s->fact_meta[op->result_base+j] & PY_HIR_FACT_DEFINED)) return false;
        }
    }
    for(int32_t id=0; id<cfg->block_count; ++id) {
        if(!active[id]) continue;
        const PyHirBlock* b = &cfg->blocks[id];
        for(int32_t ip=b->start; ip<b->end; ++ip) {
            PyHirSsaOp* op = &s->ops[ip];
            if(sccp_branch((Opcode)op->opcode)) {
                PyHirFact f = PyHirSsa__fact(s, s->operands[op->operand_base]);
                op->folded_truth = f.truth;
                if(fast_truth(f)) op->effects = PY_HIR_EFFECT_CONTROL;
            } else if(op->opcode == OP_UNARY_NOT) {
                PyHirFact f = PyHirSsa__fact(s, s->operands[op->operand_base]);
                if(fast_truth(f)) op->effects = 0;
                op->folded_truth = PyHirSsa__fact(s, op->result_base).truth;
            } else if(op->opcode == OP_IS_OP) {
                op->folded_truth = PyHirSsa__fact(s, op->result_base).truth;
            } else if(op->opcode == OP_UNARY_INVERT) {
                PyHirFact f = PyHirSsa__fact(s, s->operands[op->operand_base]);
                if(f.exact && f.type == tp_int) op->effects = 0;
            }
        }
    }
    return true;
}
