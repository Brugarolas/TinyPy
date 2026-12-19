#include "tinypy/compiler/hir_source.h"
#include "tinypy/compiler/hir_gvn.h"
#include "tinypy/compiler/arena.h"

/* The table is bounded by the existing SSA value budget. Only exact constant
 * pool identities and effect-free operations on stable operands are interned.
 * In particular, LOAD_FAST can be a live frame alias in RegVM, so it must not
 * be equated with another load, even if the local SSA version matches. */
#if (TINYPY_HIR_GVN || TINYPY_HIR_LICM) && !TINYPY_ENABLE_WATCHDOG
static bool literal(const CodeObject* co, PyHirSourceHeader bc) {
    switch((Opcode)bc.opcode) {
        case OP_LOAD_CONST: return bc.immediate < co->consts.length && co->consts.data;
        case OP_LOAD_SMALL_INT: case OP_LOAD_NONE: case OP_LOAD_TRUE:
        case OP_LOAD_FALSE: case OP_LOAD_ELLIPSIS: return true;
        default: return false;
    }
}

static bool same_line(const CodeObject* co, int32_t a, int32_t b) {
    if(a < 0 || b < 0 || a >= co->source_words.length || b >= co->source_words.length || !co->source_locations.data) return false;

    return PyHirSource__same_location(co, a, b);
}

typedef struct NumberKey {
    uint32_t a,b;
    uint16_t op,arg;
} NumberKey;

static bool key_equal(NumberKey a, NumberKey b) {
    return a.op==b.op && a.arg==b.arg && a.a==b.a && a.b==b.b;
}

/* Equal inline scalar payloads may have different constant-pool indices.
 * Preserve floating-point bits, including signed zero and NaN payloads.
 * For every other constant only the original pool identity is a key. */
static NumberKey literal_key(const CodeObject* co, PyHirSourceHeader bc) {
    NumberKey k={.op=bc.opcode,.arg=bc.immediate};
    uint64_t bits=0;
    if(bc.opcode==OP_LOAD_SMALL_INT) {
        k.op=UINT16_MAX; bits=(uint64_t)(int64_t)(int16_t)bc.immediate;
    } else if(bc.opcode==OP_LOAD_CONST && literal(co,bc)) {
        const py_TValue* v=c11__at(py_TValue,&co->consts,bc.immediate);
        if(!v->is_ptr && v->type==tp_int) {
            k.op=UINT16_MAX; bits=(uint64_t)v->_i64;
        } else if(!v->is_ptr && v->type==tp_float) {
            _Static_assert(sizeof(v->_f64)==sizeof(bits),"expected binary64 payload");
            k.op=UINT16_MAX-1u; memcpy(&bits,&v->_f64,sizeof(bits));
        } else return k;
    } else { k.arg=0; return k; }
    k.arg=0; k.a=(uint32_t)bits; k.b=(uint32_t)(bits>>32);
    return k;
}
#endif

#if TINYPY_HIR_GVN && !TINYPY_ENABLE_WATCHDOG
static bool pure_operator(Opcode op) {
    return op == OP_IS_OP || op == OP_UNARY_NOT || op == OP_UNARY_INVERT;
}

/* A numbered operation: the pure operators, and numeric binary operations
 * SCCP proved dispatch-free (effects cleared, only in versioned range loops). */
static bool value_operator(const PyHirSsaOp* op) {
    return pure_operator((Opcode)op->opcode) ||
           (op->opcode >= OP_BINARY_ADD && op->opcode <= OP_COMPARE_GE && !op->effects);
}

/* Only reuse a value when the original source line still has a guaranteed
 * dispatch. The immediate successor must not be another optional rewrite or
 * a store that may retarget a preceding definition. */
static bool following_anchor(const CodeObject* co, const PyHirRewrite* plan, int32_t ip, int32_t end) {
    if(ip+1 >= end || !same_line(co,ip,ip+1) || plan[ip+1].kind != PY_HIR_KEEP) return false;

    Opcode next = (Opcode)PyHirSource__header(co, ip+1).opcode;
    return (next >= OP_BINARY_ADD && next <= OP_COMPARE_GE) || next == OP_CONTAINS_OP ||
           next == OP_LOAD_SUBSCR || next == OP_CALL || next == OP_CALL_VARGS ||
           next == OP_STORE_GLOBAL || next == OP_STORE_NAME ||
           (next == OP_RETURN_VALUE && PyHirSource__header(co, ip+1).immediate != BC_RETURN_VIRTUAL);
}

typedef struct NumberEntry {
    NumberKey key;
    PyHirValueId number;
} NumberEntry;

static uint32_t hash_key(NumberKey k) {
    uint32_t h = (uint32_t)k.op * UINT32_C(0x9e3779b1) + k.arg;
    h = (h ^ k.a) * UINT32_C(0x85ebca6b);
    h = (h ^ k.b) * UINT32_C(0xc2b2ae35);
    return h ^ (h>>16);
}

static PyHirValueId intern(NumberEntry* table, unsigned mask, NumberKey key, PyHirValueId id) {
    unsigned index=hash_key(key)&mask;
    for(;;index=(index+1)&mask) {
        NumberEntry* e=&table[index];
        if(!e->number) { e->key=key; e->number=id; return id; }
        if(key_equal(e->key,key)) return e->number;
    }
}

static PyHirValueId number_op(const PyHirSsa* s, const PyHirSsaOp* op,
                              const PyHirValueId* numbers, NumberEntry* table, unsigned mask) {
    if(op->result_count!=1 || op->effects) return 0;
    Opcode opcode=(Opcode)op->opcode;
    NumberKey k={.op=op->opcode,.arg=op->arg};
    if(literal(s->cfg->source,(PyHirSourceHeader){op->opcode,op->arg,-1})) {
        k=literal_key(s->cfg->source,(PyHirSourceHeader){op->opcode,op->arg,-1});
    } else if(value_operator(op) && op->operand_count>=1 && op->operand_count<=2) {
        k.a=numbers[s->operands[op->operand_base]];
        if(!k.a) return 0;
        if(op->operand_count==2) {
            k.b=numbers[s->operands[op->operand_base+1]];
            if(!k.b) return 0;
            /* Identity is symmetric (including NaN and pointer identity). */
            if(opcode==OP_IS_OP && k.a>k.b) { uint32_t t=k.a; k.a=k.b; k.b=t; }
        }
        k.arg=opcode==OP_IS_OP ? (op->arg!=0) : 0;
    } else return 0;
    return intern(table,mask,k,op->result_base);
}
#endif

bool PyHirGvn__candidate(const PyHirCfg* cfg) {
#if TINYPY_HIR_GVN && !TINYPY_ENABLE_WATCHDOG
    const CodeObject* co=cfg->source;
    if(cfg->range_guards) return true; /* SSA is built anyway; arithmetic may be pure */

    /* A small recent-key filter avoids allocating SSA for ordinary bodies.
     * It is only a profitability hint; missed candidates are harmless. */
    NumberKey recent[8]; unsigned count=0, cursor=0, pure=0;
    for(int32_t ip=0;ip<co->source_words.length;++ip) {
        if(cfg->depth[ip]==PY_HIR_DEPTH_UNKNOWN) continue;
        if(pure_operator((Opcode)PyHirSource__header(co, ip).opcode)) {
            unsigned need=PyHirSource__header(co, ip).opcode==OP_IS_OP ? 2u : 1u;
            if(++pure>=2 && (unsigned)cfg->depth[ip]>need) return true;
        }
        if((PyHirSource__header(co, ip).opcode!=OP_LOAD_CONST && PyHirSource__header(co, ip).opcode!=OP_LOAD_SMALL_INT) || !literal(co,PyHirSource__header(co, ip)) ||
           (PyHirSource__header(co, ip).opcode==OP_LOAD_SMALL_INT && (int16_t)PyHirSource__header(co, ip).immediate>=INT8_MIN && (int16_t)PyHirSource__header(co, ip).immediate<=INT8_MAX)) continue;
        NumberKey key=literal_key(co,PyHirSource__header(co, ip));
        if(cfg->depth[ip]>0) for(unsigned j=0;j<count;++j)
            if(key_equal(recent[j],key)) return true;
        recent[cursor]=key; cursor=(cursor+1)%8; if(count<8) ++count;
    }
#else
    (void)cfg;
#endif
    return false;
}

#if TINYPY_HIR_GVN && !TINYPY_ENABLE_WATCHDOG
/* The int or float a literal operation loads: 1 int, 2 float, 0 neither. */
static int literal_number(const CodeObject* co, const PyHirSsaOp* op, int64_t* i, double* f) {
    if(op->opcode==OP_LOAD_SMALL_INT) { *i=(int16_t)op->arg; return 1; }
    if(op->opcode!=OP_LOAD_CONST || op->arg>=co->consts.length || !co->consts.data) return 0;
    const py_TValue* v=c11__at(py_TValue,&co->consts,op->arg);
    if(v->is_ptr) return 0;
    if(v->type==tp_int) { *i=v->_i64; return 1; }
    if(v->type==tp_float) { *f=v->_f64; return 2; }
    return 0;
}

/*
 * An algebraic identity of the dispatch-free binary operation `op` (SCCP
 * cleared its effects): x + 0, x - 0, x * 1, x / 1, x // 1, x | 0, x ^ 0,
 * x & -1 and shifts by 0, the constant on either side where the operation
 * commutes. The result is x itself, so x's exact type must be the result's:
 * an int with an int constant, or a float (x * 1, x * 1.0, x / 1, x - 0 and
 * x - +0.0 keep every float bit; x + 0 does not keep -0.0). Returns x's
 * operand index, or -1.
 */
static int identity_operand(const PyHirSsa* s, const PyHirSsaOp* op, const int32_t* lit_ip) {
    if(op->operand_count!=2 || op->result_count!=1 || op->effects) return -1;
    const CodeObject* co=s->cfg->source;
    const Opcode code=(Opcode)op->opcode;
    switch(code) {
        case OP_BINARY_ADD: case OP_BINARY_SUB: case OP_BINARY_MUL: case OP_BINARY_TRUEDIV:
        case OP_BINARY_FLOORDIV: case OP_BINARY_OR: case OP_BINARY_XOR: case OP_BINARY_AND:
        case OP_BINARY_LSHIFT: case OP_BINARY_RSHIFT: break;
        default: return -1;
    }
    for(int side=0;side<2;++side) {
        const PyHirValueId x=s->operands[op->operand_base+(unsigned)side];
        const PyHirValueId k=s->operands[op->operand_base+1u-(unsigned)side];
        if(!lit_ip[k]) continue;
        int64_t i=0; double f=0;
        const int kind=literal_number(co,&s->ops[lit_ip[k]-1],&i,&f);
        if(!kind) continue;
        const PyHirFact fx=PyHirSsa__fact(s,x);
        if(!fx.defined || !fx.exact || (fx.type!=tp_int && fx.type!=tp_float)) continue;
        const bool is_int=fx.type==tp_int, right=side==0;
        const bool zero=kind==1 ? i==0 : false, one=kind==1 ? i==1 : f==1.0;
        uint64_t bits; memcpy(&bits,&f,sizeof(bits));
        const bool plus_zero=kind==1 ? i==0 : bits==0;
        switch(code) {
            case OP_BINARY_ADD: if(is_int && kind==1 && zero) return side; break;
            case OP_BINARY_SUB: if(right && plus_zero && (is_int ? kind==1 : true)) return side; break;
            case OP_BINARY_MUL: if(one && (is_int ? kind==1 : true)) return side; break;
            case OP_BINARY_TRUEDIV: if(right && !is_int && one) return side; break;
            case OP_BINARY_FLOORDIV: if(right && is_int && kind==1 && one) return side; break;
            case OP_BINARY_OR: case OP_BINARY_XOR: if(is_int && kind==1 && zero) return side; break;
            case OP_BINARY_AND: if(is_int && kind==1 && i==-1) return side; break;
            case OP_BINARY_LSHIFT: case OP_BINARY_RSHIFT: if(right && is_int && kind==1 && zero) return side; break;
            default: break;
        }
    }
    return -1;
}

/* Use counts and defining operations of the function's values, computed when
 * the first rewrite needs them (most functions have none). */
typedef struct GvnUses {
    uint32_t* uses;
    int32_t* def_ip;
} GvnUses;

static bool gvn_uses(const PyHirSsa* s, FrontendArena* scratch, const uint8_t* live_blocks, GvnUses* u) {
    if(u->uses) return true;
    const size_t nv=(size_t)s->value_count+1;
    u->uses=FrontendArena__calloc(scratch,nv,sizeof(*u->uses));
    u->def_ip=FrontendArena__alloc(scratch,nv*sizeof(*u->def_ip));
    if(!u->uses || !u->def_ip) { u->uses=NULL; return false; }
    for(size_t v=0;v<nv;++v) u->def_ip[v]=-1;
    const PyHirCfg* cfg=s->cfg;
    for(int32_t b=0;b<cfg->block_count;++b) {
        if(!live_blocks[b]) continue;
        const PyHirBlock* block=&cfg->blocks[b];
        for(int32_t ip=block->start;ip<block->end;++ip) {
            const PyHirSsaOp* op=&s->ops[ip];
            for(unsigned j=0;j<op->operand_count;++j) ++u->uses[s->operands[op->operand_base+j]];
            for(unsigned j=0;j<op->result_count;++j) u->def_ip[op->result_base+j]=ip;
        }
        for(unsigned e=0;e<block->successor_count;++e) {
            const PyHirSsaEdge* edge=&s->blocks[b].edges[e];
            for(unsigned j=0;j<edge->argument_count;++j) ++u->uses[s->operands[edge->argument_base+j]];
        }
    }
    return true;
}

/* An operation a rewrite left without its only consumer, emitting nothing
 * once dropped: a literal, a pure operation, or a read of a local this block
 * already read or stored (so it cannot raise UnboundLocalError). Drops it
 * and, recursively, what only it consumed. */
static void drop_inputs(const PyHirSsa* s, PyHirRewrite* plan, uint32_t* uses, const int32_t* def_ip,
                        const PyHirValueId* numbers, int32_t block_start, int32_t ip, int skip) {
    const PyHirSsaOp* op=&s->ops[ip];
    for(unsigned j=0;j<op->operand_count;++j) {
        if((int)j==skip) continue;
        const PyHirValueId v=s->operands[op->operand_base+j];
        if(!uses[v] || --uses[v]) continue;
        const int32_t d=def_ip[v];
        if(d<block_start || d>=ip || plan[d].kind!=PY_HIR_KEEP) continue;
        const PyHirSsaOp* p=&s->ops[d];
        if(p->result_count!=1) continue;
        const bool local=p->opcode==OP_LOAD_FAST && numbers[v] && numbers[v]!=v;
        if(!local && !(literal(s->cfg->source,(PyHirSourceHeader){p->opcode,p->arg,-1}) && !p->operand_count) &&
           !(value_operator(p) && !p->effects))
            continue;
        plan[d]=(PyHirRewrite){.kind=PY_HIR_DROP_VALUE};
        drop_inputs(s,plan,uses,def_ip,numbers,block_start,d,-1);
    }
}
#endif

/*
 * Value numbering per block. Where SCCP proved the frame quiet (a fast copy
 * after its range guard, until a call: no line event and no call can rebind
 * a local), also the values fast locals hold: a computation whose number some
 * local already holds becomes a read of that local (PY_HIR_REUSE_LOCAL), and
 * an algebraic identity its operand. Elsewhere only a value still on the
 * operand stack is reused, and the operation must be followed by a dispatch
 * on its line (its line event). Elsewhere locals' types are rarely known
 * anyway: SCCP's local facts exist only in functions with versioned loops,
 * and line events clobber them outside the fast copies. The inputs a rewrite
 * leaves unused are dropped.
 */
void PyHirGvn__plan(const PyHirSsa* s, FrontendArena* scratch, PyHirRewrite* plan,
                    const uint8_t* live_blocks, const uint8_t* live_params) {
#if TINYPY_HIR_GVN && !TINYPY_ENABLE_WATCHDOG
    if(s->opaque_control || !PyHirGvn__candidate(s->cfg)) return;
    const PyHirCfg* cfg=s->cfg;
    const CodeObject* co=cfg->source;
    const uint32_t np=PyHirOpt__parameter_count(cfg);
    size_t nv=(size_t)s->value_count+1, nb=(size_t)cfg->block_count;
    const unsigned nlocals=co->nlocals>0 ? (unsigned)co->nlocals : 0;
    unsigned keys=0;
    for(int32_t ip=0;ip<co->source_words.length;++ip) {
        const PyHirSsaOp* op=&s->ops[ip];
        if(op->present && op->result_count==1 &&
           ((!op->effects && (value_operator(op) || literal(co,(PyHirSourceHeader){op->opcode,op->arg,-1}))) ||
            op->opcode==OP_LOAD_FAST)) ++keys;
    }
    unsigned cap=16;
    while(cap<2u*keys) cap*=2;
    NumberEntry* table=FrontendArena__calloc(scratch,cap,sizeof(*table));
    PyHirValueId* numbers=FrontendArena__calloc(scratch,nv,sizeof(*numbers));
    uint8_t* available=FrontendArena__calloc(scratch,nv,1);
    uint8_t* back=FrontendArena__calloc(scratch,nb,1);
    uint8_t* seen=FrontendArena__calloc(scratch,nb,1);
    int32_t* lit_ip=FrontendArena__calloc(scratch,nv,sizeof(*lit_ip));
    /* What each fast local holds: slot[l] while gen[l] is the current generation. */
    const unsigned ns=nlocals ? nlocals : 1;
    PyHirValueId* slot=FrontendArena__calloc(scratch,ns,sizeof(*slot));
    uint32_t* gen=FrontendArena__calloc(scratch,ns,sizeof(*gen));
    uint32_t current=1;
    GvnUses u={0};
    if(!table || !numbers || !available || !back || !seen || !lit_ip || !slot || !gen) return;
#define SLOT(l) (gen[l]==current ? slot[l] : 0u)
#define SET_SLOT(l, v) (slot[l]=(v), gen[l]=current)
    for(int32_t b=0;b<cfg->block_count;++b) {
        const PyHirBlock* block=&cfg->blocks[b];
        for(unsigned e=0;e<block->successor_count;++e) {
            int32_t target=block->successors[e].block;
            if(target<=b) back[target]=1;
        }
    }
    for(int32_t b=0;b<cfg->block_count;++b) {
        const PyHirBlock* block=&cfg->blocks[b];
        const PyHirSsaBlock* sb=&s->blocks[b];
        if(!live_blocks[b]) continue;
        /* Clean at the block's entry, until a call (which may start tracing). */
        bool quiet=s->traced && !s->traced[b];
        ++current;
        PyHirValueId stack[256]; unsigned depth=(unsigned)block->parameter_count;
        for(unsigned j=0;j<depth;++j) {
            PyHirValueId id=sb->parameter_base+j;
            stack[j]=id;
            /* A loop header is a new dynamic definition each iteration. A
             * conflicting or unknown merge also gets its own unique number. */
            if(back[b] || !seen[b] || !numbers[id]) numbers[id]=id;
            available[id]=(id<=np && live_params && live_params[id-1]);
        }
        for(int32_t ip=block->start;ip<block->end;++ip) {
            const PyHirSsaOp* op=&s->ops[ip];
            PyHirRewrite* r=&plan[ip];
            PyHirValueId number=number_op(s,op,numbers,table,cap-1);
            /* Where each literal operand comes from (algebraic identities). */
            if(quiet && number && op->result_count==1 && !op->operand_count &&
               literal(co,(PyHirSourceHeader){op->opcode,op->arg,-1}))
                lit_ip[op->result_base]=ip+1;
            if(quiet && op->opcode==OP_LOAD_FAST && op->result_count==1 && op->arg<nlocals && r->kind==PY_HIR_KEEP) {
                /* Two reads with nothing between them that may write the slot: one value. */
                if(!SLOT(op->arg)) SET_SLOT(op->arg,op->result_base);
                number=slot[op->arg];
            }
            if(op->result_count==1) {
                PyHirValueId id=op->result_base;
                numbers[id]=number;
                available[id]=r->kind!=PY_HIR_DROP_VALUE && r->kind!=PY_HIR_VIRTUAL_BUILD &&
                    r->kind!=PY_HIR_VIRTUAL_LOCAL_BUILD && r->kind!=PY_HIR_VIRTUAL_LOCAL_SKIP &&
                    r->kind!=PY_HIR_PEA_START && r->kind!=PY_HIR_PEA_SKIP;
                bool small=op->opcode==OP_LOAD_SMALL_INT && (int16_t)op->arg>=INT8_MIN && (int16_t)op->arg<=INT8_MAX;
                const int keep=quiet && r->kind==PY_HIR_KEEP && op->operand_count==2 && !op->effects ?
                               identity_operand(s,op,lit_ip) : -1;
                const bool reusable=number && number!=id && !small && r->kind==PY_HIR_KEEP &&
                                    op->opcode!=OP_LOAD_FAST && op->operand_count<=depth;
                const bool anchored=(keep>=0 || reusable) && (quiet || following_anchor(co,plan,ip,block->end));
                if(keep>=0 && anchored) {
                    const PyHirValueId x=s->operands[op->operand_base+(unsigned)keep];
                    if(x<=UINT16_MAX && available[x] && gvn_uses(s,scratch,live_blocks,&u)) {
                        *r=(PyHirRewrite){.kind=PY_HIR_REUSE_VALUE,.value=(uint16_t)x,.legacy_index=UINT8_MAX};
                        numbers[id]=numbers[x];
                        drop_inputs(s,plan,u.uses,u.def_ip,numbers,block->start,ip,keep);
                    }
                } else if(reusable && anchored) {
                    unsigned holder=nlocals;
                    for(unsigned l=0;quiet && l<nlocals && holder==nlocals;++l) if(SLOT(l)==number) holder=l;
                    if(holder<nlocals && gvn_uses(s,scratch,live_blocks,&u)) {
                        *r=(PyHirRewrite){.kind=PY_HIR_REUSE_LOCAL,.value=(uint16_t)holder};
                        drop_inputs(s,plan,u.uses,u.def_ip,numbers,block->start,ip,-1);
                    } else if(holder==nlocals) {
                        unsigned prefix=depth-op->operand_count;
                        for(unsigned j=0;j<prefix;++j) {
                            PyHirValueId previous=stack[j];
                            if(previous<=UINT16_MAX && available[previous] && numbers[previous]==number) {
                                *r=(PyHirRewrite){.kind=PY_HIR_REUSE_VALUE,.value=(uint16_t)previous,.legacy_index=(uint8_t)j};
                                if(gvn_uses(s,scratch,live_blocks,&u))
                                    drop_inputs(s,plan,u.uses,u.def_ip,numbers,block->start,ip,-1);
                                break;
                            }
                        }
                    }
                }
            } else for(unsigned j=0;j<op->result_count;++j) available[op->result_base+j]=1;
            /* What the locals hold afterwards. Only a store the plan keeps
             * writes the slot (a scalar bank's, or a dead one, does not). */
            if(!quiet) {
                /* Nothing to track: no line event or call can be ruled out. */
            } else if((op->opcode==OP_STORE_FAST || op->opcode==OP_DELETE_FAST) && op->arg<nlocals) {
                SET_SLOT(op->arg,0);
                if(op->opcode==OP_STORE_FAST && r->kind==PY_HIR_KEEP && op->operand_count==1) {
                    const PyHirValueId v=s->operands[op->operand_base];
                    if(!numbers[v]) numbers[v]=v;
                    SET_SLOT(op->arg,numbers[v]);
                }
            } else if(op->effects & (PY_HIR_EFFECT_CALL | PY_HIR_EFFECT_SUSPEND | PY_HIR_EFFECT_WRITE_FRAME)) {
                ++current;
                if(op->effects & (PY_HIR_EFFECT_CALL | PY_HIR_EFFECT_SUSPEND)) quiet=false;
            }
            if(ip+1<block->end && !PyHirSsa__advance(s,ip,stack,&depth)) return;
        }
        /* Forward GVN through edges of reachable blocks, even a pruned
         * outgoing edge conservatively contributes. No loop-carried equality
         * is inferred. IDs at joins are stable canonical frame copies. */
        for(unsigned e=0;e<block->successor_count;++e) {
            int32_t target=block->successors[e].block;
            if(target<=b || back[target]) continue;
            const PyHirSsaEdge* edge=&sb->edges[e];
            PyHirValueId base=s->blocks[target].parameter_base;
            for(unsigned j=0;j<edge->argument_count;++j) {
                PyHirValueId val=numbers[s->operands[edge->argument_base+j]];
                if(!seen[target]) numbers[base+j]=val;
                else if(numbers[base+j]!=val) numbers[base+j]=0;
            }
            seen[target]=1;
        }
    }
#undef SLOT
#undef SET_SLOT
#else
    (void)s;(void)scratch;(void)plan;(void)live_blocks;(void)live_params;
#endif
}

#if TINYPY_HIR_LICM && !TINYPY_ENABLE_WATCHDOG
static bool invariant_literal(const CodeObject* co, PyHirSourceHeader bc) {
    if(bc.opcode==OP_LOAD_SMALL_INT) return (int16_t)bc.immediate<INT8_MIN || (int16_t)bc.immediate>INT8_MAX;
    if(bc.opcode!=OP_LOAD_CONST || !literal(co,bc)) return false;
    /* No long-lived heap references introduced by LICM. */
    const py_TValue* v=c11__at(py_TValue,&co->consts,bc.immediate);
    return !v->is_ptr && (v->type==tp_int || v->type==tp_float);
}

static bool literal_use(const CodeObject* co, int32_t ip, int32_t end) {
    if(ip+1>=end || !same_line(co,ip,ip+1)) return false;
    Opcode next=(Opcode)PyHirSource__header(co, ip+1).opcode;
    return next>=OP_BINARY_ADD && next<=OP_COMPARE_GE;
}
#endif

bool PyHirLicm__candidate(const PyHirCfg* cfg) {
#if TINYPY_HIR_LICM && !TINYPY_ENABLE_WATCHDOG
    /* A hoistable literal anywhere and a loop: the plan decides the rest. */
    bool loop=false, literal_seen=false;
    for(int32_t b=0;b<cfg->block_count && !(loop && literal_seen);++b) {
        const PyHirBlock* block=&cfg->blocks[b];
        for(unsigned e=0;e<block->successor_count;++e) if(block->successors[e].block<=b) loop=true;
        for(int32_t ip=block->start;ip<block->end && !literal_seen;++ip)
            literal_seen=invariant_literal(cfg->source,PyHirSource__header(cfg->source, ip)) &&
                         literal_use(cfg->source,ip,block->end);
    }
    return loop && literal_seen;
#else
    (void)cfg;
    return false;
#endif
}

/*
 * LICM of literals: int and float constants (not the small ones the
 * superinstructions take as immediates) that loops feed to binary operations
 * are loaded once, by the function's prologue, into pinned registers; each use
 * reads its register. A literal is invariant everywhere, so the loop's shape
 * does not matter (while loops, nested loops, several loops): only that the
 * prologue runs once (no edge returns to the entry block). The literals with
 * the most uses, weighted by loop depth, get the PY_HIR_HOIST_MAX registers.
 */
bool PyHirLicm__plan(const PyHirSsa* s, FrontendArena* scratch, PyHirRewrite* plan, const uint8_t* live_blocks,
                     PyHirHoist* out) {
    out->count=0;
#if TINYPY_HIR_LICM && !TINYPY_ENABLE_WATCHDOG
    if(s->opaque_control || !PyHirLicm__candidate(s->cfg)) return false;
    const PyHirCfg* cfg=s->cfg; const CodeObject* co=cfg->source;
    for(int32_t b=0;b<cfg->block_count;++b)
        for(unsigned e=0;e<cfg->blocks[b].successor_count;++e)
            if(cfg->blocks[b].successors[e].block==0) return false;
    uint8_t* depth=FrontendArena__calloc(scratch,(size_t)cfg->block_count,1);
    if(!depth) return false;
    /* Blocks are in source order: a backedge latch -> header encloses
     * header..latch. */
    for(int32_t latch=0;latch<cfg->block_count;++latch) {
        if(!live_blocks[latch]) continue;
        const PyHirBlock* lb=&cfg->blocks[latch];
        for(unsigned e=0;e<lb->successor_count;++e) {
            const int32_t header=lb->successors[e].block;
            if(header<0 || header>latch) continue;
            for(int32_t b=header;b<=latch;++b) if(depth[b]<15) ++depth[b];
        }
    }
    enum { KEYS=16 };
    NumberKey keys[KEYS]; uint32_t score[KEYS]; int32_t first[KEYS]; unsigned nk=0;
    /* The candidate uses (ip, key) of one scan; the rewrite revisits them only. */
    int32_t* at=FrontendArena__alloc(scratch,(size_t)co->source_words.length*sizeof(*at));
    uint8_t* key_of=FrontendArena__alloc(scratch,(size_t)co->source_words.length);
    if(!at || !key_of) return false;
    int32_t nuse=0;
    for(int32_t b=0;b<cfg->block_count;++b) {
        if(!live_blocks[b] || !depth[b]) continue;
        const PyHirBlock* block=&cfg->blocks[b];
        for(int32_t ip=block->start;ip+1<block->end;++ip) {
            if(plan[ip].kind!=PY_HIR_KEEP || plan[ip+1].kind!=PY_HIR_KEEP ||
               !invariant_literal(co,PyHirSource__header(co, ip)) || !literal_use(co,ip,block->end)) continue;
            const NumberKey key=literal_key(co,PyHirSource__header(co, ip));
            unsigned j=0;
            while(j<nk && !key_equal(keys[j],key)) ++j;
            if(j==nk) {
                if(nk==KEYS) continue;
                keys[nk]=key; score[nk]=0; first[nk]=ip; ++nk;
            }
            score[j]+=UINT32_C(1)<<(depth[b]>8 ? 8 : depth[b]);
            at[nuse]=ip; key_of[nuse]=(uint8_t)j; ++nuse;
        }
    }
    int8_t pin[KEYS];
    memset(pin,-1,sizeof(pin));
    for(unsigned k=0;k<PY_HIR_HOIST_MAX;++k) {
        unsigned best=KEYS;
        for(unsigned j=0;j<nk;++j)
            if(pin[j]<0 && (best==KEYS || score[j]>score[best])) best=j;
        if(best==KEYS) break;
        pin[best]=(int8_t)out->count;
        out->literal_ip[out->count++]=first[best];
    }
    for(int32_t u=0;u<nuse;++u)
        if(pin[key_of[u]]>=0) plan[at[u]]=(PyHirRewrite){.kind=PY_HIR_REUSE_HOIST,.immediate=pin[key_of[u]]};
    return out->count!=0;
#else
    (void)s;(void)scratch;(void)plan;(void)live_blocks;
    return false;
#endif
}
