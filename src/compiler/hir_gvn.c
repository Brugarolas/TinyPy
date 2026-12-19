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

void PyHirGvn__plan(const PyHirSsa* s, FrontendArena* scratch, PyHirRewrite* plan,
                    const uint8_t* live_blocks, const uint8_t* live_params) {
#if TINYPY_HIR_GVN && !TINYPY_ENABLE_WATCHDOG
    if(s->opaque_control || !PyHirGvn__candidate(s->cfg)) return;
    const PyHirCfg* cfg=s->cfg;
    const CodeObject* co=cfg->source;
    const uint32_t np=PyHirOpt__parameter_count(cfg);
    size_t nv=(size_t)s->value_count+1, nb=(size_t)cfg->block_count;
    unsigned keys=0;
    for(int32_t ip=0;ip<co->source_words.length;++ip) {
        const PyHirSsaOp* op=&s->ops[ip];
        if(op->present && op->result_count==1 && !op->effects &&
           (value_operator(op) || literal(co,(PyHirSourceHeader){op->opcode,op->arg,-1}))) ++keys;
    }
    unsigned cap=16;
    while(cap<2u*keys) cap*=2;
    NumberEntry* table=FrontendArena__calloc(scratch,cap,sizeof(*table));
    PyHirValueId* numbers=FrontendArena__calloc(scratch,nv,sizeof(*numbers));
    uint8_t* available=FrontendArena__calloc(scratch,nv,1);
    uint8_t* back=FrontendArena__calloc(scratch,nb,1);
    uint8_t* seen=FrontendArena__calloc(scratch,nb,1);
    if(!table || !numbers || !available || !back || !seen) return;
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
            if(op->result_count==1) {
                PyHirValueId id=op->result_base;
                numbers[id]=number;
                available[id]=r->kind!=PY_HIR_DROP_VALUE && r->kind!=PY_HIR_VIRTUAL_BUILD &&
                    r->kind!=PY_HIR_VIRTUAL_LOCAL_BUILD && r->kind!=PY_HIR_VIRTUAL_LOCAL_SKIP &&
                    r->kind!=PY_HIR_PEA_START && r->kind!=PY_HIR_PEA_SKIP;
                bool small=op->opcode==OP_LOAD_SMALL_INT && (int16_t)op->arg>=INT8_MIN && (int16_t)op->arg<=INT8_MAX;
                if(number && !small && r->kind==PY_HIR_KEEP && op->operand_count<=depth &&
                   following_anchor(co,plan,ip,block->end)) {
                    unsigned prefix=depth-op->operand_count;
                    for(unsigned j=0;j<prefix;++j) {
                        PyHirValueId previous=stack[j];
                        if(previous<=UINT16_MAX && available[previous] && numbers[previous]==number) {
                            *r=(PyHirRewrite){.kind=PY_HIR_REUSE_VALUE,.value=(uint16_t)previous,.legacy_index=(uint8_t)j};
                            break;
                        }
                    }
                }
            } else for(unsigned j=0;j<op->result_count;++j) available[op->result_base+j]=1;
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
        }
    }
    bool chosen[KEYS]={false};
    for(unsigned k=0;k<PY_HIR_HOIST_MAX;++k) {
        unsigned best=KEYS;
        for(unsigned j=0;j<nk;++j)
            if(!chosen[j] && (best==KEYS || score[j]>score[best])) best=j;
        if(best==KEYS) break;
        chosen[best]=true;
        out->literal_ip[out->count]=first[best];
        for(int32_t b=0;b<cfg->block_count;++b) {
            if(!live_blocks[b] || !depth[b]) continue;
            const PyHirBlock* block=&cfg->blocks[b];
            for(int32_t ip=block->start;ip+1<block->end;++ip)
                if(plan[ip].kind==PY_HIR_KEEP && plan[ip+1].kind==PY_HIR_KEEP &&
                   invariant_literal(co,PyHirSource__header(co, ip)) && literal_use(co,ip,block->end) &&
                   key_equal(keys[best],literal_key(co,PyHirSource__header(co, ip))))
                    plan[ip]=(PyHirRewrite){.kind=PY_HIR_REUSE_HOIST,.immediate=(int16_t)out->count};
        }
        ++out->count;
    }
    return out->count!=0;
#else
    (void)s;(void)scratch;(void)plan;(void)live_blocks;
    return false;
#endif
}
