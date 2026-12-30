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

static bool sccp_binary_opcode(Opcode op) { return op >= OP_BINARY_ADD && op <= OP_COMPARE_GE; }
static bool sccp_int(PyHirFact f) { return f.defined && f.exact && f.type == tp_int; }
/* An int or a float (possibly not knowing which: a numeric local guard). */
static bool sccp_num(PyHirFact f) {
    return f.defined && f.types && !(f.types & ~(PY_HIR_T_INT | PY_HIR_T_FLOAT));
}
static PyHirFact sccp_number(uint16_t types) {
    if(types == PY_HIR_T_INT) return exact(tp_int, PY_HIR_TRUTH_UNKNOWN);
    if(types == PY_HIR_T_FLOAT) return exact(tp_float, PY_HIR_TRUTH_UNKNOWN);
    return (PyHirFact){.types = types, .defined = 1};
}

/* fastpath.h's tinypy_int_floordiv / tinypy_int_mod (b != 0), for folding. */
static int64_t sccp_floordiv(int64_t a, int64_t b) {
    if(b == -1) return (int64_t)(0 - (uint64_t)a);
    int64_t q = a / b;
    if(a % b != 0 && ((a < 0) != (b < 0))) q--;
    return q;
}
static int64_t sccp_mod(int64_t a, int64_t b) {
    if(b == -1) return 0;
    int64_t r = a % b;
    if(r != 0 && ((r < 0) != (b < 0))) r += b;
    return r;
}

/*
 * A binary operation the RegVM computes without dispatch (reg_binary and the
 * specialized/superinstruction forms test these types first): never calls
 * Python, never raises. Exact ints for every integer operator, divisions only
 * by a known nonzero int; int/float mixes for + - *, comparisons and true
 * division (by a nonzero int, or a float known truthy: nonzero, as a float
 * literal other than 0.0 is). An int64 overflow promotes to a bigint in C
 * (intops.h), still without dispatch: the value is then unknown here, the
 * type fact stays "int". Shifts fold only for counts in [0, 63] whose result
 * fits. Bools are a separate type: they dispatch.
 */
static bool sccp_numeric(Opcode op, PyHirFact a, PyHirFact b, PyHirFact* out) {
    const bool known = a.integer_known && b.integer_known;
    const bool nonzero_int = sccp_int(b) && b.integer_known && b.integer != 0;
    /* reg_binary divides by a float other than 0.0 without dispatch (NaN included). */
    const bool nonzero_float = b.defined && b.exact && b.type == tp_float && b.truth == PY_HIR_TRUTH_TRUE;
    if(sccp_int(a) && sccp_int(b)) {
        const uint64_t x = (uint64_t)a.integer, y = (uint64_t)b.integer;
        const PyHirFact any = exact(tp_int, PY_HIR_TRUTH_UNKNOWN);
        int64_t r;
        switch(op) {
            case OP_BINARY_ADD: *out = known && !__builtin_add_overflow(a.integer, b.integer, &r) ? integer_fact(r) : any; return true;
            case OP_BINARY_SUB: *out = known && !__builtin_sub_overflow(a.integer, b.integer, &r) ? integer_fact(r) : any; return true;
            case OP_BINARY_MUL: *out = known && !__builtin_mul_overflow(a.integer, b.integer, &r) ? integer_fact(r) : any; return true;
            case OP_BINARY_AND: *out = known ? integer_fact((int64_t)(x & y)) : any; return true;
            case OP_BINARY_OR: *out = known ? integer_fact((int64_t)(x | y)) : any; return true;
            case OP_BINARY_XOR: *out = known ? integer_fact((int64_t)(x ^ y)) : any; return true;
            case OP_BINARY_LSHIFT: case OP_BINARY_RSHIFT:
                if(known && b.integer >= 0 && b.integer < 64) {
                    if(op == OP_BINARY_RSHIFT) *out = integer_fact(a.integer >> b.integer);
                    else if((((int64_t)(x << y)) >> b.integer) == a.integer) *out = integer_fact((int64_t)(x << y));
                    else *out = any;
                } else *out = any;
                return true;
            case OP_BINARY_FLOORDIV: case OP_BINARY_MOD:
                if(!nonzero_int) return false;
                if(!a.integer_known || (b.integer == -1 && a.integer == INT64_MIN)) *out = any;
                else *out = integer_fact(op == OP_BINARY_MOD ? sccp_mod(a.integer, b.integer)
                                                             : sccp_floordiv(a.integer, b.integer));
                return true;
            case OP_BINARY_TRUEDIV:
                if(!nonzero_int) return false;
                *out = exact(tp_float, PY_HIR_TRUTH_UNKNOWN);
                return true;
            case OP_COMPARE_LT: case OP_COMPARE_LE: case OP_COMPARE_EQ:
            case OP_COMPARE_NE: case OP_COMPARE_GT: case OP_COMPARE_GE: {
                PyHirTruth t = PY_HIR_TRUTH_UNKNOWN;
                if(known) {
                    const int64_t l = a.integer, r = b.integer;
                    bool v = op == OP_COMPARE_LT ? l < r : op == OP_COMPARE_LE ? l <= r :
                             op == OP_COMPARE_EQ ? l == r : op == OP_COMPARE_NE ? l != r :
                             op == OP_COMPARE_GT ? l > r : l >= r;
                    t = v ? PY_HIR_TRUTH_TRUE : PY_HIR_TRUTH_FALSE;
                }
                *out = exact(tp_bool, t);
                return true;
            }
            default: return false;
        }
    }
    if(sccp_num(a) && sccp_num(b)) {
        switch(op) {
            case OP_BINARY_ADD: case OP_BINARY_SUB: case OP_BINARY_MUL:
                /* int op int stays an int; anything with a float is a float. */
                *out = sccp_number((uint16_t)((a.types & b.types & PY_HIR_T_INT) |
                                              ((a.types | b.types) & PY_HIR_T_FLOAT)));
                return true;
            case OP_BINARY_TRUEDIV:
                /* Float values are not tracked, but a literal's truth says it is nonzero. */
                if(!nonzero_int && !nonzero_float) return false;
                *out = exact(tp_float, PY_HIR_TRUTH_UNKNOWN); return true;
            case OP_COMPARE_LT: case OP_COMPARE_LE: case OP_COMPARE_EQ:
            case OP_COMPARE_NE: case OP_COMPARE_GT: case OP_COMPARE_GE:
                *out = exact(tp_bool, PY_HIR_TRUTH_UNKNOWN); return true;
            default: return false;
        }
    }
    return false;
}

/* The effects of `op` under the current facts (its structural effects in
 * op->effects are an upper bound). Only the CALL bit decides whether an
 * operation may rebind this frame's locals (an exec reached from here). */
static uint16_t sccp_effects(const PyHirSsa* s, const PyHirSsaOp* op, const uint8_t* pure) {
    const PyHirValueId* ids = op->operand_count ? s->operands + op->operand_base : NULL;
    const Opcode code = (Opcode)op->opcode;
    if(pure && pure[op - s->ops]) {
        if(code == OP_CALL) /* a guarded construction (hir_class.h): like a BUILD */
            return PY_HIR_EFFECT_ALLOCATE | PY_HIR_EFFECT_RAISE | PY_HIR_EFFECT_READ_HEAP | PY_HIR_EFFECT_WRITE_HEAP;
        return code == OP_STORE_SUBSCR || code == OP_STORE_ATTR ? PY_HIR_EFFECT_WRITE_HEAP : 0;
    }
    if(sccp_binary_opcode(code) && op->operand_count == 2) {
        PyHirFact ignored;
        if(sccp_numeric(code, PyHirSsa__fact(s, ids[0]), PyHirSsa__fact(s, ids[1]), &ignored)) return 0;
        return op->effects;
    }
    switch(code) {
        case OP_FOR_ITER: {
            /* range_iterator__iternext: C, no dispatch, no exception. */
            PyHirFact it = PyHirSsa__fact(s, ids[0]);
            if(it.defined && it.exact && it.type == tp_range_iterator) return PY_HIR_EFFECT_CONTROL;
            break;
        }
        case OP_POP_JUMP_IF_FALSE: case OP_POP_JUMP_IF_TRUE:
        case OP_JUMP_IF_TRUE_OR_POP: case OP_JUMP_IF_FALSE_OR_POP:
            if(fast_truth(PyHirSsa__fact(s, ids[0]))) return PY_HIR_EFFECT_CONTROL;
            break;
        case OP_UNARY_NOT:
            if(fast_truth(PyHirSsa__fact(s, ids[0]))) return 0;
            break;
        case OP_UNARY_INVERT: {
            PyHirFact a = PyHirSsa__fact(s, ids[0]);
            if(a.exact && a.type == tp_int) return 0;
            break;
        }
        case OP_STORE_GLOBAL:
            /* A module's NameDict or a plain dict with a str key: never runs
             * Python code (Frame__setglobal). */
            return PY_HIR_EFFECT_WRITE_HEAP | PY_HIR_EFFECT_ALLOCATE;
        case OP_LOAD_GLOBAL: case OP_LOAD_NONLOCAL:
            /* The same lookups (Frame__getglobal, then builtins; or a closure
             * cell): no Python code, at most a NameError. */
            return PY_HIR_EFFECT_READ_HEAP | PY_HIR_EFFECT_RAISE;
        case OP_BEGIN_TRY: case OP_END_TRY:
            /* A handler entry pushed or popped (Frame__begin_try,
             * VM__pop_exc_info): no Python code. */
            return PY_HIR_EFFECT_CONTROL;
        default: break;
    }
    return op->effects;
}

static PyHirFact sccp_evaluate(const PyHirSsa* s, const PyHirSsaOp* op, Bytecode bc) {
    const PyHirValueId* ids = op->operand_count ? s->operands + op->operand_base : NULL;
    if(sccp_binary_opcode((Opcode)bc.op) && op->operand_count == 2) {
        PyHirFact a = PyHirSsa__fact(s, ids[0]), b = PyHirSsa__fact(s, ids[1]), f;
        /* Stay optimistic until both operands are known (or known dynamic). */
        if(!a.defined || !b.defined) return (PyHirFact){0};
        if(sccp_numeric((Opcode)bc.op, a, b, &f)) return f;
    }
    switch(bc.op) {
        case OP_GUARD_RANGE_LOOP: return exact(tp_range_iterator, PY_HIR_TRUTH_UNKNOWN);
        case OP_FOR_ITER: {
            PyHirFact it = PyHirSsa__fact(s, ids[0]);
            if(!it.defined) return (PyHirFact){0};
            if(it.exact && it.type == tp_range_iterator) return exact(tp_int, PY_HIR_TRUTH_UNKNOWN);
            break;
        }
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

/*
 * Facts of fast locals, per block entry. A LOAD_FAST reads the fact of the
 * value its slot holds, which an exact analysis can know: only exec/eval
 * called with one argument while this frame is on top rebinds its fast
 * locals (tinypy_push_special_locals). That needs an operation that may call
 * (CALL effect under the current facts) or, through an embedder's trace
 * callback, a line event: RegVM only raises those for a frame in its slow
 * mode, which is sticky for the invocation and (in builds without the JIT,
 * the only ones that version loops) is entered only at frame entry or after
 * a call (CALL, CALL_VARGS, FOR_UNPACK). OP_GUARD_RANGE_LOOP passes only while
 * the frame has never been slow, so after it no trace event can have reached
 * this frame, and none can until the next call. Elsewhere every line
 * boundary may be a trace event that clobbers all locals. GC callbacks
 * (backedges, calls) get two arguments and cannot rebind them.
 *
 * The guard's proof is retroactive (the frame was never slow in this
 * invocation), so each state has three parts: the facts with line-event
 * clobbers (read by LOAD_FAST), the facts with call clobbers only, which
 * become the first part on the guard's fallthrough, and the facts no call
 * clobbers. The last become the other two on a resume guard's fallthrough
 * (OP_GUARD_RESUME after calls in a fast copy): passing it proves that since
 * the range guard nothing inspected the frame (RegVM__force_frame sets X),
 * so no exec rebound a local and no tracing or replaced builtin appeared.
 *
 * Only versioned range loops make this worthwhile (lines rarely stay the
 * same otherwise), so the analysis runs only in their functions.
 */
#define SCCP_AGG_MAX 4
/* Records: header (kind | outer width << 8 | flat width << 12 | class id
 * << 16 | SCCP_AGG_ALIASED), shape (4 bits per outer component: the width
 * of a tuple built inside the same expression, which the record flattens, or
 * 0), then the facts of the flat components (PY_HIR_EA_MAX_WIDTH at most). */
#define SCCP_AGG_WORDS 10
/* An instance record (hir_class.h): kind | argc << 8 | class id << 16, then
 * the facts of the constructor's arguments (each in at most one field). */
enum { SCCP_AGG_TUPLE = 1, SCCP_AGG_LIST = 2, SCCP_AGG_INSTANCE = 3 };
#define SCCP_AGG_OUTER(header) (((header) >> 8) & 15u)
#define SCCP_AGG_FLAT(header) (((header) >> 12) & 15u)
#define SCCP_AGG_HEADER(kind, outer, flat) ((uint32_t)(kind) | ((uint32_t)(outer) << 8) | ((uint32_t)(flat) << 12))
/* The flat offset of outer component c; *inner: the width of the tuple
 * flattened there, or 0. */
static unsigned sccp_agg_offset(const uint32_t* rec, unsigned c, unsigned* inner) {
    unsigned off = 0;
    for(unsigned i = 0; i < c; ++i) {
        const unsigned w = (rec[1] >> (4u * i)) & 15u;
        off += w ? w : 1u;
    }
    *inner = (rec[1] >> (4u * c)) & 15u;
    return off;
}
/* A list or instance some other reference may name (its local was used
 * other than by a projection): the record holds until code runs or the heap
 * is written (sccp_agg_clobber). */
#define SCCP_AGG_ALIASED (UINT32_C(1) << 24)

typedef struct SccpLocals {
    unsigned count;          /* tracked slots: all of nlocals */
    unsigned width;          /* 3 * count: [effective][call clobbers only][no call clobbers] */
    uint32_t* meta;          /* [block][width] packed like fact_meta; 0 = bottom */
    int64_t* ints;           /* [block][width] integer payloads, NULL if impossible */
    uint8_t* trace;          /* [block] the frame may be in slow (traced) mode */
    uint8_t* seen;           /* [block] entry state initialized */
    uint32_t cur_meta[192];
    int64_t cur_ints[192];
    uint8_t cur_trace;
    /* Locals holding a tuple or list built in this function, while the
     * frame is clean (cur_trace == 0: after the range guard, which also
     * checked that list/tuple subscripts are the builtin ones, and no call
     * since). Each record is SCCP_AGG_WORDS words: kind | width << 8, then
     * the packed facts of its components (no integer payloads). A list that
     * may be aliased (any other use of its local) loses its record. Three
     * copies, like the facts: current, with call clobbers only, and with no
     * call clobbers. */
    unsigned agg_count;
    unsigned agg_words;      /* 3 * agg_count * SCCP_AGG_WORDS */
    int8_t agg_of[64];       /* slot -> record, -1 if untracked */
    uint32_t* agg;           /* [block][agg_words] */
    uint32_t cur_agg[3 * SCCP_AGG_MAX * SCCP_AGG_WORDS];
    /* The current state, kept across a handler entry (which joins an unknown one). */
    uint32_t saved_meta[192];
    uint32_t saved_agg[3 * SCCP_AGG_MAX * SCCP_AGG_WORDS];
    uint8_t* pure;           /* [ip] a subscript proven to be a builtin projection */
    /* Constructor entry guards (hir_class.h): bit `slot` while no call or
     * global store happened since the entry guard of that slot passed, on
     * every path (resume guards do not restore it). Line events need not
     * clear it: covered guards are only in the fast copy of the guard's loop,
     * entered through its range guard, which proves that no trace callback
     * ran in this invocation; after it only a call can start tracing. */
    uint8_t cur_classes;
    uint8_t* classes;        /* [block] */
    uint16_t class_name[PY_HIR_CTOR_SLOTS]; /* the global (name index) each slot's guard checked */
    /* The last projection of a flattened tuple in this block (its record,
     * flat offset and width), for a subscript of it two operations later. */
    int32_t inner_ip;
    unsigned inner_rec, inner_offset, inner_width;
} SccpLocals;

static PyHirFact sccp_unpack(uint32_t m, int64_t value) {
    int32_t type = (int32_t)(m & UINT32_C(0xffff));
    if(type > INT16_MAX) type -= 65536;
    return (PyHirFact){
        .integer = (m & PY_HIR_FACT_INTEGER) ? value : 0,
        .type = (py_Type)type,
        .types = (uint16_t)((m >> 16) & PY_HIR_FACT_TYPE_MASK),
        .exact = (uint8_t)((m >> 27) & 1u),
        .truth = (uint8_t)((m >> 28) & 3u),
        .defined = (uint8_t)((m >> 30) & 1u),
        .integer_known = (uint8_t)((m >> 31) & 1u),
    };
}
static uint32_t sccp_pack(PyHirFact f) {
    return (uint16_t)f.type | ((uint32_t)f.types << 16) | ((uint32_t)f.exact << 27) |
           ((uint32_t)f.truth << 28) | ((uint32_t)f.defined << 30) | ((uint32_t)f.integer_known << 31);
}
/* Clobber every slot: the effective part only (a line event) or the first
 * two (a call), facts and aggregate records alike. */
static void sccp_locals_top(SccpLocals* l, bool call) {
    const unsigned n = call ? 2u * l->count : l->count;
    for(unsigned i = 0; i < n; ++i) l->cur_meta[i] = PY_HIR_FACT_DEFINED;
    for(unsigned a = 0; a < (call ? 2u : 1u) * l->agg_count; ++a) l->cur_agg[a * SCCP_AGG_WORDS] = 0;
}
static void sccp_locals_store(SccpLocals* l, unsigned slot, PyHirFact f) {
    if(!l->ints) f.integer_known = 0, f.integer = 0;
    const uint32_t m = f.defined ? sccp_pack(f) : 0;
    for(unsigned part = 0; part < 3; ++part) {
        l->cur_meta[part * l->count + slot] = m;
        if(l->ints) l->cur_ints[part * l->count + slot] = f.integer;
    }
}
/* Aggregate record a in copy `part` (0 current, 1 call clobbers only, 2 none). */
static uint32_t* sccp_agg_part(SccpLocals* l, unsigned part, unsigned a) {
    return l->cur_agg + (part * l->agg_count + a) * SCCP_AGG_WORDS;
}
static uint32_t* sccp_agg(SccpLocals* l, unsigned a) { return sccp_agg_part(l, 0, a); }
/* After changing record a in the current copy (clean code): the same in all. */
static void sccp_agg_publish(SccpLocals* l, unsigned a) {
    for(unsigned part = 1; part < 3; ++part)
        memcpy(sccp_agg_part(l, part, a), sccp_agg(l, a), SCCP_AGG_WORDS * sizeof(uint32_t));
}
/* Forget record a in every copy. */
static void sccp_agg_forget(SccpLocals* l, unsigned a) {
    for(unsigned part = 0; part < 3; ++part) sccp_agg_part(l, part, a)[0] = 0;
}
static void sccp_agg_copy(SccpLocals* l, unsigned to, unsigned from) {
    if(l->agg_count) memcpy(sccp_agg_part(l, to, 0), sccp_agg_part(l, from, 0), l->agg_count * SCCP_AGG_WORDS * sizeof(uint32_t));
}
/* Copy one part of the facts over another (n slots, with integer payloads). */
static void sccp_locals_copy(SccpLocals* l, unsigned to, unsigned from) {
    memcpy(l->cur_meta + to * l->count, l->cur_meta + from * l->count, l->count * sizeof(uint32_t));
    if(l->ints) memcpy(l->cur_ints + to * l->count, l->cur_ints + from * l->count, l->count * sizeof(int64_t));
}
/* Join the current state into block `dst`'s entry; true if it changed. */
static bool sccp_locals_join(SccpLocals* l, int32_t dst, uint8_t trace) {
    uint32_t* meta = l->meta + (size_t)dst * l->width;
    int64_t* ints = l->ints ? l->ints + (size_t)dst * l->width : NULL;
    uint32_t* agg = l->agg ? l->agg + (size_t)dst * l->agg_words : NULL;
    if(!l->seen[dst]) {
        l->seen[dst] = 1;
        l->trace[dst] = trace;
        l->classes[dst] = l->cur_classes;
        memcpy(meta, l->cur_meta, l->width * sizeof(*meta));
        if(ints) memcpy(ints, l->cur_ints, l->width * sizeof(*ints));
        if(agg) memcpy(agg, l->cur_agg, l->agg_words * sizeof(*agg));
        return true;
    }
    bool changed = false;
    if(trace && !l->trace[dst]) { l->trace[dst] = 1; changed = true; }
    if(l->classes[dst] & ~l->cur_classes) { l->classes[dst] &= l->cur_classes; changed = true; }
    for(unsigned a = 0; agg && a < 3u * l->agg_count; ++a) {
        uint32_t* d = agg + a * SCCP_AGG_WORDS;
        const uint32_t* in = l->cur_agg + a * SCCP_AGG_WORDS;
        if(!d[0]) continue;
        /* Aliased on either path: aliased (the facts stay those of one object). */
        if((in[0] | SCCP_AGG_ALIASED) != (d[0] | SCCP_AGG_ALIASED) || in[1] != d[1]) { d[0] = 0; changed = true; continue; }
        if((in[0] & SCCP_AGG_ALIASED) && !(d[0] & SCCP_AGG_ALIASED)) { d[0] |= SCCP_AGG_ALIASED; changed = true; }
        for(unsigned i = 2; i < 2u + SCCP_AGG_FLAT(d[0]); ++i) {
            if(!(in[i] & PY_HIR_FACT_DEFINED)) continue;
            if(!(d[i] & PY_HIR_FACT_DEFINED)) { d[i] = in[i]; changed = true; continue; }
            const uint32_t j = sccp_pack(join(sccp_unpack(d[i], 0), sccp_unpack(in[i], 0)));
            if(j != d[i]) { d[i] = j; changed = true; }
        }
    }
    for(unsigned i = 0; i < l->width; ++i) {
        const uint32_t in = l->cur_meta[i];
        if(!(in & PY_HIR_FACT_DEFINED)) continue; /* bottom adds nothing */
        const int64_t in_int = ints ? l->cur_ints[i] : 0;
        if(!(meta[i] & PY_HIR_FACT_DEFINED)) {
            meta[i] = in;
            if(ints) ints[i] = in_int;
            changed = true;
            continue;
        }
        PyHirFact a = sccp_unpack(meta[i], ints ? ints[i] : 0);
        PyHirFact j = join(a, sccp_unpack(in, in_int));
        if(equal_fact(a, j)) continue;
        meta[i] = sccp_pack(j);
        if(ints) ints[i] = j.integer;
        changed = true;
    }
    return changed;
}

/* `LOAD_FAST p; <int constant>; LOAD_SUBSCR` (or STORE_SUBSCR, whose
 * container and index are its second and third operands) at `ip`: the
 * tracked record of p, the component's flat offset and the width of a tuple
 * flattened there (or 0), or NULL. */
static uint32_t* sccp_agg_site(SccpLocals* l, const PyHirSsa* s, int32_t start, int32_t ip, unsigned* offset,
                               unsigned* inner) {
    if(ip < start + 2 || l->cur_trace || !l->agg_count) return NULL;
    const PyHirSsaOp* op = &s->ops[ip];
    const PyHirSsaOp* load = &s->ops[ip - 2];
    const PyHirSsaOp* key = &s->ops[ip - 1];
    const unsigned base = op->opcode == OP_STORE_SUBSCR ? 1u : 0u;
    if((op->opcode != OP_LOAD_SUBSCR && op->opcode != OP_STORE_SUBSCR) || op->operand_count != base + 2u ||
       load->opcode != OP_LOAD_FAST || load->result_count != 1 || load->arg >= 64 ||
       key->result_count != 1 || s->operands[op->operand_base + base] != load->result_base ||
       s->operands[op->operand_base + base + 1u] != key->result_base) return NULL;
    const int a = l->agg_of[load->arg];
    if(a < 0) return NULL;
    uint32_t* rec = l->cur_agg + (unsigned)a * SCCP_AGG_WORDS;
    const unsigned kind = rec[0] & 255u, width = SCCP_AGG_OUTER(rec[0]);
    if(!kind || kind == SCCP_AGG_INSTANCE || (op->opcode == OP_STORE_SUBSCR && kind != SCCP_AGG_LIST)) return NULL;
    const PyHirFact k = PyHirSsa__fact(s, key->result_base);
    if(!k.exact || k.type != tp_int || !k.integer_known) return NULL;
    int64_t i = k.integer;
    if(i < 0) i += (int64_t)width;
    if(i < 0 || i >= (int64_t)width) return NULL;
    *offset = sccp_agg_offset(rec, (unsigned)i, inner);
    return rec;
}

/* Header, shape and facts of a record from its outer components `ids` (n):
 * a component built by a BUILD_TUPLE earlier in [from, to) is flattened
 * (its items stay as they were: a tuple never changes). */
static void sccp_agg_fill(const PyHirSsa* s, int32_t from, int32_t to, const PyHirValueId* ids, unsigned n,
                          unsigned kind, uint32_t* rec) {
    unsigned flat = 0;
    uint32_t shape = 0;
    for(unsigned i = 0; i < n; ++i) {
        const PyHirSsaOp* inner = NULL;
        for(int32_t j = to - 1; j >= from && !inner; --j)
            if(s->ops[j].result_count == 1 && s->ops[j].result_base == ids[i]) inner = &s->ops[j];
        if(inner && (inner->opcode != OP_BUILD_TUPLE || !inner->arg || inner->operand_count != inner->arg ||
                     flat + inner->arg + (n - i - 1u) > PY_HIR_EA_MAX_WIDTH)) inner = NULL;
        const unsigned w = inner ? inner->arg : 1u;
        for(unsigned k = 0; k < w; ++k) {
            PyHirFact c = PyHirSsa__fact(s, inner ? s->operands[inner->operand_base + k] : ids[i]);
            c.integer_known = 0;
            c.integer = 0;
            rec[2 + flat + k] = c.defined ? sccp_pack(c) : 0;
        }
        if(inner) shape |= (uint32_t)w << (4u * i);
        flat += w;
    }
    rec[0] = SCCP_AGG_HEADER(kind, n, flat);
    rec[1] = shape;
}

/* `x; <int constant>; LOAD_SUBSCR` at ip where x is a tuple a record
 * flattened, projected by the operation two before (l->inner_ip): the flat
 * offset of the item in that record, or -1. */
static int sccp_agg_nested(const SccpLocals* l, const PyHirSsa* s, int32_t ip, uint32_t** rec) {
    if(l->inner_ip < 0 || l->inner_ip != ip - 2 || l->cur_trace) return -1;
    const PyHirSsaOp* op = &s->ops[ip];
    const PyHirSsaOp* key = &s->ops[ip - 1];
    if(op->opcode != OP_LOAD_SUBSCR || op->operand_count != 2 || key->result_count != 1 ||
       s->operands[op->operand_base] != s->ops[ip - 2].result_base ||
       s->operands[op->operand_base + 1] != key->result_base) return -1;
    const PyHirFact k = PyHirSsa__fact(s, key->result_base);
    if(!k.exact || k.type != tp_int || !k.integer_known) return -1;
    int64_t i = k.integer;
    if(i < 0) i += (int64_t)l->inner_width;
    if(i < 0 || i >= (int64_t)l->inner_width) return -1;
    *rec = (uint32_t*)l->cur_agg + l->inner_rec * SCCP_AGG_WORDS;
    if(!((*rec)[0] & 255u)) return -1;
    return (int)(l->inner_offset + (unsigned)i);
}

/* May change an aliased list or instance: code that runs, or a heap write
 * other than to a fresh object, a global or a tracked binding's projection
 * (which updates its own record). */
static bool sccp_agg_clobbers(const PyHirSsaOp* op, uint16_t effects) {
    if(effects & (PY_HIR_EFFECT_CALL | PY_HIR_EFFECT_SUSPEND)) return true;
    if(!(effects & PY_HIR_EFFECT_WRITE_HEAP)) return false;
    switch((Opcode)op->opcode) {
        case OP_BUILD_TUPLE: case OP_BUILD_LIST: case OP_STORE_GLOBAL: case OP_CALL: return false;
        default: return true;
    }
}
static void sccp_agg_clobber(SccpLocals* l) {
    for(unsigned a = 0; a < 3u * l->agg_count; ++a)
        if(l->cur_agg[a * SCCP_AGG_WORDS] & SCCP_AGG_ALIASED) l->cur_agg[a * SCCP_AGG_WORDS] = 0;
}

/* The fact of a field's constant (hir_class.h). */
static PyHirFact sccp_constant_fact(const py_TValue* v) {
    switch(v->type) {
        case tp_NoneType: return exact(tp_NoneType, PY_HIR_TRUTH_FALSE);
        case tp_bool: return exact(tp_bool, v->_bool ? PY_HIR_TRUTH_TRUE : PY_HIR_TRUTH_FALSE);
        case tp_int: return integer_fact(v->_i64);
        case tp_float: return exact(tp_float, v->_f64 != 0.0 ? PY_HIR_TRUTH_TRUE : PY_HIR_TRUTH_FALSE);
        default: return (PyHirFact){.defined = 1};
    }
}

/* `LOAD_FAST p; LOAD_ATTR f` or `LOAD_FAST p; STORE_ATTR f` (p the object)
 * with LOAD_FAST at `ip`: the field index of f in the class of the instance
 * record `rec`, else -1. */
static int sccp_attr_field(const PyHirSsa* s, int32_t ip, int32_t end, const uint32_t* rec, const PyHirClass** cls) {
    if(ip + 1 >= end || (rec[0] & 255u) != SCCP_AGG_INSTANCE) return -1;
    const PyHirSsaOp* load = &s->ops[ip];
    const PyHirSsaOp* op = &s->ops[ip + 1];
    const unsigned object = op->opcode == OP_STORE_ATTR ? 1u : 0u;
    if((op->opcode != OP_LOAD_ATTR && op->opcode != OP_STORE_ATTR) || op->operand_count != object + 1u ||
       load->result_count != 1 || s->operands[op->operand_base + object] != load->result_base ||
       op->arg >= s->cfg->source->names.length) return -1;
    const PyHirClass* c = PyHirClass__get((uint8_t)(rec[0] >> 16));
    if(!c) return -1;
    if(cls) *cls = c;
    return PyHirClass__field(c, c11__getitem(py_Name, &s->cfg->source->names, op->arg));
}

/* A LOAD_FAST at `ip` whose only use is the container of the subscript two
 * operations later: it does not alias the object. */
static bool sccp_agg_projection_load(const PyHirSsa* s, int32_t ip, int32_t end) {
    if(ip + 2 >= end) return false;
    const PyHirSsaOp* op = &s->ops[ip + 2];
    const unsigned base = op->opcode == OP_STORE_SUBSCR ? 1u : 0u;
    return (op->opcode == OP_LOAD_SUBSCR || op->opcode == OP_STORE_SUBSCR) && op->operand_count == base + 2u &&
           s->ops[ip + 1].result_count == 1 && s->operands[op->operand_base + base] == s->ops[ip].result_base &&
           s->operands[op->operand_base + base + 1u] == s->ops[ip + 1].result_base;
}

/* Join along an edge after a guard: a numeric local guard's fallthrough knows
 * its local is a number, a tuple local guard's (slot | width << 8) that it is
 * an exact tuple of numbers; the range guard's resets X (the third part
 * restarts from the second); a resume guard's restores the third part. */
enum { SCCP_EDGE_PLAIN, SCCP_EDGE_NUMERIC, SCCP_EDGE_TUPLE, SCCP_EDGE_RANGE, SCCP_EDGE_RESUME, SCCP_EDGE_CLASS };
static bool sccp_locals_edge(SccpLocals* l, int32_t dst, int kind, unsigned slot) {
    if(kind == SCCP_EDGE_PLAIN) return sccp_locals_join(l, dst, l->cur_trace);
    if(kind == SCCP_EDGE_CLASS) { /* a constructor entry guard's fallthrough */
        const uint8_t saved = l->cur_classes;
        l->cur_classes |= (uint8_t)(1u << slot);
        const bool changed = sccp_locals_join(l, dst, l->cur_trace);
        l->cur_classes = saved;
        return changed;
    }
    uint32_t meta[192], agg[3 * SCCP_AGG_MAX * SCCP_AGG_WORDS];
    int64_t ints[192];
    memcpy(meta, l->cur_meta, l->width * sizeof(uint32_t));
    if(l->ints) memcpy(ints, l->cur_ints, l->width * sizeof(int64_t));
    memcpy(agg, l->cur_agg, l->agg_words * sizeof(uint32_t));
    uint8_t trace = 0;
    if(kind == SCCP_EDGE_NUMERIC) {
        const uint32_t number = sccp_pack(sccp_number(PY_HIR_T_INT | PY_HIR_T_FLOAT));
        for(unsigned part = 0; part < 3; ++part) l->cur_meta[part * l->count + slot] = number;
        trace = l->cur_trace;
    } else if(kind == SCCP_EDGE_TUPLE) {
        /* An exact tuple of `width` numbers (int or float) in `slot`. */
        const unsigned width = slot >> 8;
        slot &= 255u;
        const uint32_t tuple = sccp_pack(exact(tp_tuple, PY_HIR_TRUTH_TRUE));
        const uint32_t number = sccp_pack(sccp_number(PY_HIR_T_INT | PY_HIR_T_FLOAT));
        for(unsigned part = 0; part < 3; ++part) {
            l->cur_meta[part * l->count + slot] = tuple;
            if(l->ints) l->cur_ints[part * l->count + slot] = 0;
        }
        const int a = slot < 64 ? l->agg_of[slot] : -1;
        if(a >= 0 && width >= 1 && width <= PY_HIR_EA_MAX_WIDTH) {
            uint32_t* rec = sccp_agg(l, (unsigned)a);
            rec[0] = SCCP_AGG_HEADER(SCCP_AGG_TUPLE, width, width);
            rec[1] = 0;
            for(unsigned i = 0; i < width; ++i) rec[2 + i] = number;
            sccp_agg_publish(l, (unsigned)a);
        }
        trace = l->cur_trace;
    } else if(kind == SCCP_EDGE_RANGE) {
        sccp_locals_copy(l, 0, 1);
        sccp_locals_copy(l, 2, 1);
        sccp_agg_copy(l, 0, 1);
        sccp_agg_copy(l, 2, 1);
    } else {
        sccp_locals_copy(l, 0, 2);
        sccp_locals_copy(l, 1, 2);
        sccp_agg_copy(l, 0, 2);
        sccp_agg_copy(l, 1, 2);
    }
    const bool changed = sccp_locals_join(l, dst, trace);
    memcpy(l->cur_meta, meta, l->width * sizeof(uint32_t));
    if(l->ints) memcpy(l->cur_ints, ints, l->width * sizeof(int64_t));
    memcpy(l->cur_agg, agg, l->agg_words * sizeof(uint32_t));
    return changed;
}

static void sccp_enqueue(int32_t id, int32_t* work, uint8_t* queued, int32_t* count) {
    if(!queued[id]) {
        queued[id] = 1;
        work[(*count)++] = id;
    }
}

static bool sccp(PyHirSsa* s, FrontendArena* arena, FrontendArena* keep) {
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
    const CodeObject* co = cfg->source;
    SccpLocals inline_locals;
    SccpLocals* locals = NULL;
    /* Also with try statements (PyHirCfg::handlers_only): a handler's entry
     * knows nothing (below). */
    if(cfg->range_guards && (!s->opaque_control || cfg->handlers_only) && co->nlocals > 0 && co->nlocals <= 64) {
        locals = &inline_locals;
        locals->count = (unsigned)co->nlocals;
        locals->width = 3u * locals->count;
        locals->meta = FrontendArena__calloc(arena, nb * locals->width, sizeof(*locals->meta));
        locals->ints = s->fact_integers ? FrontendArena__calloc(arena, nb * locals->width, sizeof(*locals->ints)) : NULL;
        locals->trace = FrontendArena__calloc(arena, nb, 1);
        locals->seen = FrontendArena__calloc(arena, nb, 1);
        locals->classes = FrontendArena__calloc(arena, nb, 1);
        locals->cur_classes = 0;
        /* Entry guards: the name each slot's class was loaded by (else none). */
        for(unsigned j = 0; j < PY_HIR_CTOR_SLOTS; ++j) locals->class_name[j] = UINT16_MAX;
        for(int32_t ip = 1; ip < co->source_words.length; ++ip) {
            const PyHirSsaOp* g = &s->ops[ip];
            if(g->present && g->opcode == OP_GUARD_CTOR && (g->arg & PY_HIR_CTOR_ENTRY) && s->ops[ip - 1].present)
                locals->class_name[PY_HIR_CTOR_SLOT(g->arg)] = s->ops[ip - 1].arg;
        }
        if(!locals->meta || (s->fact_integers && !locals->ints) || !locals->trace || !locals->seen || !locals->classes)
            return false;
        /* Aggregate records for the locals some `BUILD_TUPLE/BUILD_LIST n;
         * STORE_FAST` assigns (n <= PY_HIR_EA_MAX_WIDTH), at most SCCP_AGG_MAX. */
        locals->agg_count = 0;
        locals->agg = NULL;
        locals->pure = NULL;
        memset(locals->agg_of, -1, sizeof(locals->agg_of));
        bool ctors = false;
        for(int32_t ip = 1; ip < co->source_words.length; ++ip) {
            const PyHirSsaOp* st = &s->ops[ip];
            const PyHirSsaOp* build = &s->ops[ip - 1];
            int32_t callee;
            const bool ctor = build->present && build->opcode == OP_CALL && PyHirSsa__ctor_site(s, ip - 1, &callee);
            ctors |= ctor;
            if(locals->agg_count >= SCCP_AGG_MAX || !st->present || !build->present || st->opcode != OP_STORE_FAST ||
               st->arg >= locals->count || locals->agg_of[st->arg] >= 0) continue;
            if(!ctor && ((build->opcode != OP_BUILD_TUPLE && build->opcode != OP_BUILD_LIST) ||
                         !build->arg || build->arg > PY_HIR_EA_MAX_WIDTH)) continue;
            locals->agg_of[st->arg] = (int8_t)locals->agg_count++;
        }
        locals->agg_words = 3u * locals->agg_count * SCCP_AGG_WORDS;
        if(ctors && !locals->agg_count) {
            locals->pure = FrontendArena__calloc(arena, (size_t)co->source_words.length, 1);
            if(!locals->pure) return false;
        }
        if(locals->agg_count) {
            locals->agg = FrontendArena__calloc(arena, nb * locals->agg_words, sizeof(*locals->agg));
            locals->pure = FrontendArena__calloc(arena, (size_t)co->source_words.length, 1);
            if(!locals->agg || !locals->pure) return false;
        }
        /* Entry: parameters and unbound slots are unknown in all three parts
         * (sccp_locals_top leaves the third, which no call clobbers), no
         * records; the caller may trace. */
        for(unsigned i = 0; i < locals->width; ++i) locals->cur_meta[i] = PY_HIR_FACT_DEFINED;
        memset(locals->cur_agg, 0, sizeof(locals->cur_agg));
        memset(locals->cur_ints, 0, sizeof(locals->cur_ints));
        sccp_locals_join(locals, 0, 1);
    }
    active[0] = 1;
    sccp_enqueue(0, work, queued, &count);
    /* Charge visits by block size plus edge arguments. On exhaustion use
     * the previous conservative solver, not a partially converged result. */
    uint64_t budget = 32u*((uint64_t)cfg->source->source_words.length + s->operand_count + nb + 1u);
    if(locals) budget += 32u*(uint64_t)nb*locals->width;
    while(count) {
        int32_t id = work[--count];
        queued[id] = 0;
        const PyHirBlock* b = &cfg->blocks[id];
        const PyHirSsaBlock* sb = &s->blocks[id];
        uint64_t cost = (uint64_t)(b->end-b->start)+1u;
        for(unsigned e=0; e<b->successor_count; ++e) cost += sb->edges[e].argument_count;
        if(locals) cost += locals->width;
        if(cost > budget) return false;
        budget -= cost;
        if(locals) {
            memcpy(locals->cur_meta, locals->meta + (size_t)id * locals->width, locals->width * sizeof(uint32_t));
            if(locals->ints) memcpy(locals->cur_ints, locals->ints + (size_t)id * locals->width, locals->width * sizeof(int64_t));
            if(locals->agg)
                memcpy(locals->cur_agg, locals->agg + (size_t)id * locals->agg_words,
                       locals->agg_words * sizeof(uint32_t));
            locals->cur_trace = locals->trace[id];
            locals->cur_classes = locals->classes[id];
            locals->inner_ip = -1;
        }
        for(int32_t ip=b->start; ip<b->end; ++ip) {
            PyHirSsaOp* op = &s->ops[ip];
            if(locals) {
                /* A line event in a frame that may be traced clobbers every local. */
                if(locals->cur_trace && (ip == b->start || !PyHirSource__same_location(co, ip-1, ip)))
                    sccp_locals_top(locals, false);
                if(op->opcode == OP_STORE_NAME || op->opcode == OP_DELETE_NAME) locals->cur_classes = 0;
                if(op->opcode == OP_STORE_GLOBAL || op->opcode == OP_DELETE_GLOBAL)
                    for(unsigned j = 0; j < PY_HIR_CTOR_SLOTS; ++j)
                        if(locals->class_name[j] == op->arg) locals->cur_classes &= (uint8_t)~(1u << j);
                if(locals->pure && op->opcode == OP_GUARD_CTOR && (op->arg & PY_HIR_CTOR_COVERED))
                    locals->pure[ip] = (locals->cur_classes >> PY_HIR_CTOR_SLOT(op->arg)) & 1u;
                if(op->opcode == OP_LOAD_FAST && op->arg < locals->count && op->result_count == 1) {
                    PyHirFact f = sccp_unpack(locals->cur_meta[op->arg], locals->ints ? locals->cur_ints[op->arg] : 0);
                    if(f.defined) sccp_update(s, op->result_base, f);
                    /* Any use of a list or an instance other than a projection
                     * (a field's, for an instance) may alias it. */
                    const int a = locals->agg_of[op->arg];
                    if(a >= 0)
                        for(unsigned part = 0; part < 3; ++part) {
                            uint32_t* rec = sccp_agg_part(locals, part, (unsigned)a);
                            const unsigned kind = rec[0] & 255u;
                            if(kind == SCCP_AGG_INSTANCE ? sccp_attr_field(s, ip, b->end, rec, NULL) < 0
                                                         : kind == SCCP_AGG_LIST && !sccp_agg_projection_load(s, ip, b->end))
                                rec[0] |= SCCP_AGG_ALIASED;
                        }
                    continue; /* reads change no slot and never call */
                }
                if(locals->pure && (op->opcode == OP_LOAD_ATTR || op->opcode == OP_STORE_ATTR)) {
                    /* A field of a tracked instance: its argument's fact (or its
                     * constant's); a store to an argument's field only writes. */
                    const PyHirSsaOp* load = ip > b->start ? &s->ops[ip - 1] : NULL;
                    const int a = load && load->opcode == OP_LOAD_FAST && load->arg < 64 ? locals->agg_of[load->arg] : -1;
                    uint32_t* rec = a >= 0 && !locals->cur_trace ? sccp_agg(locals, (unsigned)a) : NULL;
                    const PyHirClass* cls = NULL;
                    const int field = rec ? sccp_attr_field(s, ip - 1, b->end, rec, &cls) : -1;
                    const int k = field >= 0 ? cls->fields[field].component : -1;
                    unsigned inner = 0;
                    const unsigned offset = k >= 0 ? sccp_agg_offset(rec, (unsigned)k, &inner) : 0;
                    locals->pure[ip] = field >= 0 && (op->opcode == OP_LOAD_ATTR || (k >= 0 && !inner));
                    if(locals->pure[ip] && op->opcode == OP_LOAD_ATTR) {
                        if(inner) { /* a tuple built for the argument: its items follow */
                            sccp_update(s, op->result_base, exact(tp_tuple, PY_HIR_TRUTH_TRUE));
                            locals->inner_ip = ip;
                            locals->inner_rec = (unsigned)a;
                            locals->inner_offset = offset;
                            locals->inner_width = inner;
                        } else {
                            sccp_update(s, op->result_base, k >= 0 ? sccp_unpack(rec[2 + offset], 0)
                                                                   : sccp_constant_fact(&cls->fields[field].constant));
                        }
                        continue;
                    }
                    if(locals->pure[ip]) {
                        PyHirFact v = PyHirSsa__fact(s, s->operands[op->operand_base]);
                        v.integer_known = 0;
                        v.integer = 0;
                        rec[2 + offset] = v.defined ? sccp_pack(v) : 0;
                        sccp_agg_publish(locals, (unsigned)a);
                        continue;
                    }
                    if(field >= 0) sccp_agg_forget(locals, (unsigned)a); /* a constant or nested field changes */
                }
                if(locals->pure && op->opcode == OP_CALL) {
                    /* A guarded construction whose arguments ran no code since
                     * the guard: an allocation (hir_class.h). */
                    int32_t callee = ip;
                    bool pure = !locals->cur_trace && PyHirSsa__ctor_site(s, ip, &callee);
                    /* A covered guard holds only where SCCP proved it. */
                    if(pure && (s->ops[callee - 1].arg & PY_HIR_CTOR_COVERED)) pure = locals->pure[callee - 1] != 0;
                    for(int32_t j = callee; pure && j < ip; ++j)
                        pure = !(sccp_effects(s, &s->ops[j], locals->pure) & PY_HIR_EFFECT_CALL);
                    locals->pure[ip] = pure;
                }
                if(locals->pure && (op->opcode == OP_LOAD_SUBSCR || op->opcode == OP_STORE_SUBSCR)) {
                    unsigned offset = 0, inner = 0;
                    uint32_t* rec = sccp_agg_site(locals, s, b->start, ip, &offset, &inner);
                    /* An item of a flattened tuple: its fact (a tuple's subscript). */
                    uint32_t* outer = NULL;
                    const int leaf = rec ? -1 : sccp_agg_nested(locals, s, ip, &outer);
                    if(leaf >= 0) {
                        locals->pure[ip] = 1;
                        sccp_update(s, op->result_base, sccp_unpack(outer[2 + (unsigned)leaf], 0));
                        continue;
                    }
                    if(rec && op->opcode == OP_STORE_SUBSCR && inner) { /* replaces a flattened tuple */
                        sccp_agg_forget(locals, (unsigned)(rec - locals->cur_agg) / SCCP_AGG_WORDS);
                        rec = NULL;
                    }
                    locals->pure[ip] = rec != NULL;
                    if(rec && op->opcode == OP_LOAD_SUBSCR) {
                        if(inner) {
                            sccp_update(s, op->result_base, exact(tp_tuple, PY_HIR_TRUTH_TRUE));
                            locals->inner_ip = ip;
                            locals->inner_rec = (unsigned)(rec - locals->cur_agg) / SCCP_AGG_WORDS;
                            locals->inner_offset = offset;
                            locals->inner_width = inner;
                        } else sccp_update(s, op->result_base, sccp_unpack(rec[2 + offset], 0));
                        continue;
                    }
                    if(rec) {
                        PyHirFact v = PyHirSsa__fact(s, s->operands[op->operand_base]);
                        v.integer_known = 0;
                        v.integer = 0;
                        rec[2 + offset] = v.defined ? sccp_pack(v) : 0;
                        /* Clean here: every copy holds the same record. */
                        sccp_agg_publish(locals, (unsigned)(rec - locals->cur_agg) / SCCP_AGG_WORDS);
                        continue;
                    }
                }
            }
            if(op->result_count == 1) {
                sccp_update(s, op->result_base, sccp_evaluate(s, op, (Bytecode){op->opcode,op->arg}));
            } else {
                /* Multi-result instructions (e.g. unpack/method load) are
                 * dynamic until their own semantic transfer is implemented. */
                for(unsigned j=0; j<op->result_count; ++j)
                    sccp_update(s, op->result_base+j, (PyHirFact){.defined=1});
            }
            if(locals) {
                if(op->opcode == OP_STORE_FAST && op->arg < locals->count && op->operand_count == 1) {
                    sccp_locals_store(locals, op->arg, PyHirSsa__fact(s, s->operands[op->operand_base]));
                    const int a = locals->agg_of[op->arg];
                    if(a >= 0) {
                        /* A fresh tuple or list keeps its components' facts. */
                        uint32_t* rec = locals->cur_agg + (unsigned)a * SCCP_AGG_WORDS;
                        const PyHirSsaOp* build = ip > b->start ? &s->ops[ip - 1] : NULL;
                        rec[0] = 0;
                        int32_t callee;
                        const uint8_t cls = build && build->opcode == OP_CALL && locals->pure && locals->pure[ip - 1] &&
                                            s->operands[op->operand_base] == build->result_base
                                            ? PyHirSsa__ctor_site(s, ip - 1, &callee) : 0;
                        if(cls && !locals->cur_trace && build->arg <= PY_HIR_EA_MAX_WIDTH) {
                            /* A fresh instance: its arguments' facts. */
                            sccp_agg_fill(s, b->start, ip - 1, s->operands + build->operand_base + 2u, build->arg,
                                          SCCP_AGG_INSTANCE, rec);
                            rec[0] |= (uint32_t)cls << 16;
                        } else if(!locals->cur_trace && build &&
                           (build->opcode == OP_BUILD_TUPLE || build->opcode == OP_BUILD_LIST) &&
                           build->arg >= 1 && build->arg <= PY_HIR_EA_MAX_WIDTH && build->operand_count == build->arg &&
                           build->result_count == 1 && s->operands[op->operand_base] == build->result_base) {
                            sccp_agg_fill(s, b->start, ip - 1, s->operands + build->operand_base, build->arg,
                                          build->opcode == OP_BUILD_TUPLE ? SCCP_AGG_TUPLE : SCCP_AGG_LIST, rec);
                        }
                        sccp_agg_publish(locals, (unsigned)a);
                    }
                } else if(op->opcode == OP_DELETE_FAST && op->arg < locals->count) {
                    for(unsigned part = 0; part < 3; ++part)
                        locals->cur_meta[part * locals->count + op->arg] = PY_HIR_FACT_DEFINED;
                    if(op->arg < 64 && locals->agg_of[op->arg] >= 0)
                        sccp_agg_forget(locals, (unsigned)locals->agg_of[op->arg]);
                }
                const uint16_t effects = sccp_effects(s, op, locals->pure);
                if(locals->agg_count && sccp_agg_clobbers(op, effects)) sccp_agg_clobber(locals);
                if(effects & (PY_HIR_EFFECT_CALL | PY_HIR_EFFECT_SUSPEND)) locals->cur_classes = 0;
                if(effects & PY_HIR_EFFECT_CALL) {
                    sccp_locals_top(locals, true);
                    locals->cur_trace = 1; /* the callee may have started tracing */
                }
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
            if(locals) {
                /* Passing the range guard proves the frame never ran slow in
                 * this invocation: no line event reached it, only calls clobbered. */
                const Opcode last = b->start < b->end ? (Opcode)s->ops[b->end-1].opcode : OP_NO_OP;
                const bool fall = edge.kind == PY_HIR_EDGE_FALLTHROUGH;
                int kind = SCCP_EDGE_PLAIN;
                unsigned slot = 0;
                if(fall && last == OP_GUARD_NUMERIC_LOCAL && s->ops[b->end-1].arg < locals->count) {
                    kind = SCCP_EDGE_NUMERIC;
                    slot = s->ops[b->end-1].arg;
                } else if(fall && last == OP_GUARD_TUPLE_LOCAL && (s->ops[b->end-1].arg & 255u) < locals->count) {
                    kind = SCCP_EDGE_TUPLE;
                    slot = (s->ops[b->end-1].arg & 255u) | ((((unsigned)s->ops[b->end-1].arg >> 8) + 1u) << 8);
                } else if(fall && last == OP_GUARD_RANGE_LOOP) kind = SCCP_EDGE_RANGE;
                else if(fall && last == OP_GUARD_RESUME) kind = SCCP_EDGE_RESUME;
                else if(fall && last == OP_GUARD_CTOR && (s->ops[b->end-1].arg & PY_HIR_CTOR_ENTRY)) {
                    kind = SCCP_EDGE_CLASS;
                    slot = PY_HIR_CTOR_SLOT(s->ops[b->end-1].arg);
                }
                if(edge.kind == PY_HIR_EDGE_HANDLER_ENTRY) {
                    /* An exception may leave the try body anywhere: the
                     * handler knows no local's value, holds no record and may
                     * run traced. */
                    memcpy(locals->saved_meta, locals->cur_meta, locals->width * sizeof(uint32_t));
                    if(locals->agg) memcpy(locals->saved_agg, locals->cur_agg, locals->agg_words * sizeof(uint32_t));
                    const uint8_t trace = locals->cur_trace, classes = locals->cur_classes;
                    for(unsigned i = 0; i < locals->width; ++i) locals->cur_meta[i] = PY_HIR_FACT_DEFINED;
                    if(locals->agg) memset(locals->cur_agg, 0, locals->agg_words * sizeof(uint32_t));
                    locals->cur_classes = 0;
                    changed |= sccp_locals_join(locals, edge.block, 1);
                    memcpy(locals->cur_meta, locals->saved_meta, locals->width * sizeof(uint32_t));
                    if(locals->agg) memcpy(locals->cur_agg, locals->saved_agg, locals->agg_words * sizeof(uint32_t));
                    locals->cur_trace = trace;
                    locals->cur_classes = classes;
                } else {
                    changed |= sccp_locals_edge(locals, edge.block, kind, slot);
                }
            }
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
            } else if(sccp_binary_opcode((Opcode)op->opcode) || op->opcode == OP_FOR_ITER ||
                      (cfg->handlers_only && (op->opcode == OP_BEGIN_TRY || op->opcode == OP_END_TRY))) {
                op->effects = sccp_effects(s, op, NULL);
            } else if(op->opcode == OP_GUARD_CTOR) {
                /* Proven covered: emits nothing (its branch never runs). */
                op->effects = locals && locals->pure && locals->pure[ip] && (op->arg & PY_HIR_CTOR_COVERED)
                              ? 0 : PY_HIR_EFFECT_CONTROL;
            } else if(locals && locals->pure && locals->pure[ip]) {
                /* A builtin projection of a tracked tuple or list (dispatch-free,
                 * in range): no call, no exception. */
                op->effects = sccp_effects(s, op, locals->pure);
            }
        }
    }
    if(locals) {
        /* Published for escape analysis (hir_ea.c): where the frame is clean. */
        uint8_t* traced = FrontendArena__alloc(keep, nb);
        if(traced) {
            for(size_t b = 0; b < nb; ++b) traced[b] = !locals->seen[b] || locals->trace[b];
            s->traced = traced;
        }
    }
    return true;
}
