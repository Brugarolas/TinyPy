/* Direct SSA emitter. Value locations are not operand-stack positions.
 * Special control uses verified canonical exception and suspension state. */


/* The high byte holds the physical register; the low 24 bits link only
 * currently live aliases of that register. Dead definitions are never scanned
 * during a snapshot. All structural IDs fit the link by construction. */
#define DIRECT_ALIAS_MASK UINT32_C(0x00ffffff)
#define DIRECT_UNBOUND UINT32_MAX
typedef struct HirDirectValue { uint32_t uses, location; } HirDirectValue;
_Static_assert(PY_HIR_STRUCT_MAX_VALUES < DIRECT_ALIAS_MASK, "SSA IDs must fit alias links");
static uint32_t direct_location(uint16_t reg, PyHirValueId next) {
    return ((uint32_t)reg << 24) | next;
}
typedef struct HirDirectProjection {
    PyHirValueId result, source;
    int32_t literal_ip; /* -1 for an existing SSA operand */
    bool snapshot;
} HirDirectProjection;
typedef struct HirDirectRegion {
    int32_t end;
    uint32_t base;
    uint16_t count;
} HirDirectRegion;
typedef struct HirDirect {
    RegBuilder* b;
    const PyHirSsa* s;
    HirDirectValue* values;
    const PyHirRewrite* plan;
    const uint8_t* live_blocks;
    const uint8_t* live_params;
    HirDirectRegion* regions;
    c11_vector projections; /* HirDirectProjection */
    uint8_t* virtuals; /* Width of each non-materialized SSA value. */
    uint8_t virtual_live, local_virtual_live;
    bool guarded_local;
    const PyHirHoist* hoist;
    PyHirValueId refs[REG_MAX_REGISTERS]; /* heads of live alias lists */
    /* Registers whose alias list is not empty (refs[r] != 0), so resetting
     * the busy temporaries before every operation copies four words instead
     * of scanning every register. Kept by direct_set_head. */
    uint64_t live[REG_MAX_REGISTERS / 64];
} HirDirect;
static void direct_set_head(HirDirect* d, unsigned reg, PyHirValueId head) {
    d->refs[reg]=head;
    const uint64_t bit=UINT64_C(1)<<(reg&63u);
    if(head) d->live[reg>>6]|=bit; else d->live[reg>>6]&=~bit;
}

static bool direct_supported(Opcode op) {
    if(is_binary_opcode(op) || op == OP_IS_OP || op == OP_CONTAINS_OP) return true;
    switch(op) {
        case OP_NO_OP: case OP_POP_TOP: case OP_DUP_TOP: case OP_DUP_TOP_TWO: case OP_ROT_TWO: case OP_ROT_THREE:
        case OP_LOAD_FAST: case OP_STORE_FAST: case OP_DELETE_FAST:
        case OP_STORE_GLOBAL: case OP_STORE_NAME: case OP_DELETE_GLOBAL: case OP_DELETE_NAME:
        case OP_PRINT_EXPR: case OP_POP_IMPORT_STAR: case OP_IMPORT_PATH:
        case OP_BEGIN_CLASS: case OP_END_CLASS: case OP_STORE_CLASS_ATTR:
        case OP_ADD_CLASS_ANNOTATION: case OP_LOAD_CLASS_GLOBAL:
        case OP_LOAD_CONST: case OP_LOAD_NONE: case OP_LOAD_TRUE: case OP_LOAD_FALSE:
        case OP_LOAD_SMALL_INT: case OP_LOAD_ELLIPSIS: case OP_LOAD_NULL:
        case OP_LOAD_NAME_AS_INT: case OP_LOAD_GLOBAL: case OP_LOAD_NONLOCAL: case OP_LOAD_NAME:
        case OP_LOAD_FUNCTION: case OP_BUILD_BYTES: case OP_BUILD_IMAG: case OP_UNARY_STAR: case OP_MATCH_PATTERN: case OP_UNARY_NEGATIVE: case OP_UNARY_NOT: case OP_UNARY_INVERT:
        case OP_UNARY_POSITIVE: case OP_GET_ITER: case OP_LOAD_SUBSCR: case OP_STORE_SUBSCR: case OP_DELETE_SUBSCR:
        case OP_LOAD_ATTR: case OP_LOAD_SELF_ATTR: case OP_LOAD_METHOD:
        case OP_CALL: case OP_CALL_VARGS:
        case OP_BUILD_TUPLE: case OP_BUILD_LIST: case OP_BUILD_SET: case OP_BUILD_STRING: case OP_BUILD_DICT:
        case OP_UNPACK_SEQUENCE: case OP_UNPACK_EX: case OP_BUILD_SLICE:
        case OP_STORE_ATTR: case OP_STORE_SELF_ATTR: case OP_DELETE_ATTR: case OP_FORMAT_STRING:
        case OP_LIST_APPEND: case OP_SET_ADD: case OP_DICT_ADD:
        case OP_JUMP_FORWARD: case OP_LOOP_BREAK: case OP_LOOP_CONTINUE:
        case OP_POP_JUMP_IF_FALSE: case OP_POP_JUMP_IF_TRUE:
        case OP_JUMP_IF_TRUE_OR_POP: case OP_JUMP_IF_FALSE_OR_POP: case OP_FOR_ITER:
        case OP_SHORTCUT_IF_FALSE_OR_POP: case OP_POP_JUMP_IF_NOT_MATCH: case OP_GUARD_RANGE_LOOP:
        case OP_GUARD_NUMERIC_LOCAL: case OP_GUARD_RESUME: case OP_GUARD_TUPLE_LOCAL: case OP_GUARD_CTOR:
        case OP_BEGIN_TRY: case OP_END_TRY: case OP_HANDLE_EXCEPTION:
        case OP_PUSH_EXCEPTION: case OP_EXCEPTION_MATCH: case OP_RE_RAISE:
        case OP_YIELD_VALUE: case OP_YIELD_RESUME: case OP_GET_AWAITABLE:
        case OP_AWAIT: case OP_YIELD_FROM: case OP_GET_AITER: case OP_GET_ANEXT:
        case OP_END_ASYNC_FOR: case OP_ASYNC_WITH_ENTER: case OP_ASYNC_WITH_EXIT: case OP_WITH_ENTER: case OP_WITH_EXIT:
        case OP_RETURN_VALUE: case OP_SAVE_RETURN: case OP_CAPTURE_NAME: case OP_CAPTURE_SCOPE:
        case OP_MAKE_CELL: case OP_LOAD_DEREF: case OP_STORE_DEREF: case OP_DELETE_DEREF:
        case OP_STORE_CLOSURE:
        case OP_RAISE: case OP_RAISE_ASSERT: case OP_RAISE_CURRENT: return true;
        default: return false;
    }
}
static bool direct_candidate(const PyHirCfg* cfg, const PyHirRewrite* plan) {
    const CodeObject* co=cfg->source;
    if(co->source_words.length<1 || co->source_words.length>TINYPY_HIR_DIRECT_MAX_OPS ||
       PyHirSource__count(co)<0) return false;

    for(int32_t ip=0;ip<co->source_words.length;++ip) {
        if(cfg->depth[ip]==PY_HIR_DEPTH_UNKNOWN) continue;
        if(!direct_supported((Opcode)PyHirSource__header(co, ip).opcode)) return false;
        if(plan && plan[ip].kind>PY_HIR_REWRITE_LAST) return false;
    }
    return true;
}
static bool direct_bind(HirDirect* d, PyHirValueId id, uint16_t reg) {
    if(!id || id>d->s->value_count || reg>=REG_MAX_REGISTERS ||
       d->values[id].location!=DIRECT_UNBOUND || !ensure_reg(d->b,reg)) return false;
    HirDirectValue* value=&d->values[id];
    value->location=direct_location(reg,value->uses ? d->refs[reg] : 0);
    if(value->uses) direct_set_head(d,reg,id);
    return true;
}
static bool direct_read(HirDirect* d, PyHirValueId id, uint16_t* reg) {
    if(!id || id>d->s->value_count || !d->values[id].uses || d->values[id].location==DIRECT_UNBOUND) return false;
    *reg=(uint16_t)(d->values[id].location>>24); return true;
}
static bool direct_consume(HirDirect* d, PyHirValueId id) {
    uint16_t r;
    if(!direct_read(d,id,&r)) return false;
    if(--d->values[id].uses==0) {
        PyHirValueId at=d->refs[r], prev=0;
        while(at && at!=id) { prev=at; at=d->values[at].location&DIRECT_ALIAS_MASK; }
        if(!at) return false;
        PyHirValueId next=d->values[id].location&DIRECT_ALIAS_MASK;
        if(prev) d->values[prev].location=direct_location(r,next);
        else direct_set_head(d,r,next);
        d->values[id].location=direct_location(r,0);
    }
    return true;
}
static void direct_reset(HirDirect* d) {
    /* Busy: the registers from alloc_base up holding a live value. */
    const unsigned base=d->b->alloc_base;
    for(unsigned w=0;w<REG_MAX_REGISTERS/64;++w) {
        const unsigned lo=w*64u;
        uint64_t m=d->live[w];
        if(base>=lo+64u) m=0;
        else if(base>lo) m&=~UINT64_C(0)<<(base-lo);
        d->b->temp_busy[w]=m;
    }
    if(d->virtual_live || d->local_virtual_live)
        for(unsigned r=d->b->virtual_base;r<d->b->temp_base;++r) temp_mark_busy(d->b,r);
}
static bool direct_pinned_bank(const HirDirect* d,unsigned reg) {
    return d->local_virtual_live && reg>=d->b->virtual_base &&
           reg<d->b->virtual_base+d->local_virtual_live;
}
static bool direct_result(HirDirect* d, uint16_t x, uint16_t y, uint16_t* dst) {
    uint16_t best=HIR_DEAD_REG;
    if(x<REG_MAX_REGISTERS && x>=d->b->alloc_base && !d->refs[x] && !direct_pinned_bank(d,x)) best=x;
    if(y<REG_MAX_REGISTERS && y>=d->b->alloc_base && !d->refs[y] && !direct_pinned_bank(d,y) && y<best) best=y;
    if(best!=HIR_DEAD_REG) { *dst=best; return true; }
    return alloc_temp(d->b,dst);
}
/* Snapshot old aliases before overwriting an observable local. */
static bool direct_snapshot(HirDirect* d, uint16_t reg) {
    if(!d->refs[reg]) return true;
    uint16_t tmp;
    if(!alloc_temp(d->b,&tmp) || !emit_move(d->b,tmp,reg)) return false;
    if(d->refs[tmp]) return false;
    for(PyHirValueId i=d->refs[reg];i;) {
        PyHirValueId next=d->values[i].location&DIRECT_ALIAS_MASK;
        d->values[i].location=direct_location(tmp,next);
        i=next;
    }
    direct_set_head(d,tmp,d->refs[reg]); direct_set_head(d,reg,0); return true;
}
/* Can a dying temporary itself become the in-place result window? */
static bool direct_reusable(HirDirect* d,uint16_t src,uint16_t width) {
    RegBuilder* b=d->b;
    bool reuse=src>=b->alloc_base && (unsigned)src+width<=REG_MAX_REGISTERS && !d->refs[src] && !direct_pinned_bank(d,src);
    for(unsigned i=1;reuse && i<width;++i) reuse=!temp_is_busy(b,src+i);
    return reuse;
}
static bool direct_inplace(HirDirect* d,uint16_t src,uint16_t width,uint16_t* dst) {
    RegBuilder* b=d->b;
    if(direct_reusable(d,src,width)) { for(unsigned i=1;i<width;++i) temp_mark_busy(b,src+i); *dst=src; return ensure_reg(b,src+width-1u); }
    return alloc_range(b,width,dst) && emit_move(b,*dst,src);
}
static bool direct_parallel_copy(HirDirect* d,uint16_t base,uint16_t* src,unsigned n,const uint8_t* live,uint16_t* cond);
/* Operands land in ascending temporaries, so one that needs no temporary (a
 * local between two computed arguments) leaves the later ones a slot short
 * of their place. The window can still start at its first operand when every
 * slot it covers is free or holds an operand that dies here: then only the
 * operands out of place move, not the whole window. */
static bool direct_window_shiftable(const HirDirect* d,const uint16_t* regs,unsigned n) {
    const RegBuilder* b=d->b;
    const unsigned base=regs[0];
    if(base<b->alloc_base || base+n>REG_MAX_REGISTERS) return false;
    for(unsigned i=0;i<n;++i) {
        const unsigned r=base+i;
        if(d->refs[r] || direct_pinned_bank(d,r)) return false;
        if(!temp_is_busy(b,r)) continue;
        bool operand=false;
        for(unsigned j=0;j<n && !operand;++j) operand=regs[j]==r;
        if(!operand) return false;
    }
    return true;
}
/* May a retargetable definition be written to the temporary `slot` instead?
 * Not when the instruction could read `slot`: a window builder creates its
 * result before it reads its items, so `BUILD_TUPLE A=4 B=4` would put the
 * tuple inside itself. (A local or a bank register, the other places a
 * definition moves to, is never part of a window.) */
static bool direct_retarget_safe(RegBytecode w,unsigned slot) {
    switch(RBC_OP(w)) {
        case RBC_LOAD_CONST: case RBC_LOAD_NONE: case RBC_LOAD_NIL: case RBC_LOAD_ELLIPSIS: case RBC_LOAD_I16:
        case RBC_LOAD_NAME_INT: case RBC_LOAD_GLOBAL: case RBC_LOAD_NONLOCAL: case RBC_LOAD_FUNCTION:
        case RBC_BUILD_BYTES: case RBC_LOAD_NAME: case RBC_LOAD_CLASS_GLOBAL: case RBC_IMPORT_PATH:
            return true; /* No register operand. */
        default: break;
    }
    const unsigned rb=RBC_B(w),rc=RBC_C(w);
    return slot!=rb && slot!=rc && !(slot>rb && slot<=rb+2u*rc);
}
static bool direct_window(HirDirect* d,const uint16_t* regs,unsigned n,uint16_t* dst) {
    RegBuilder* b=d->b;
    if(!n) { *dst=0; return true; }
    if(n>255) return false;
    uint16_t base=regs[0];
    bool reuse=base>=b->alloc_base && (unsigned)base+n<=REG_MAX_REGISTERS;
    for(unsigned i=0;reuse && i<n;++i) {
        unsigned r=base+i, src=regs[i];
        if(src==r) {
            if(d->refs[r] || direct_pinned_bank(d,r)) reuse=false;
            for(unsigned j=0;reuse && j<n;++j) if(j!=i && regs[j]==r) reuse=false;
        } else if(temp_is_busy(b,r) || (src>=base && src<(unsigned)base+n)) reuse=false;
    }
    if(!reuse && direct_window_shiftable(d,regs,n)) {
        uint16_t src[256];
        memcpy(src,regs,n*sizeof(src[0]));
        /* The previous instruction's result, when it is an operand dying
         * here, is written straight into its window slot. */
        if(b->last_def_retargetable && b->last_def>=b->alloc_base && !d->refs[b->last_def] &&
           !direct_pinned_bank(d,b->last_def)) {
            unsigned at=n,uses=0;
            for(unsigned i=0;i<n;++i) if(src[i]==b->last_def) { at=i; ++uses; }
            const uint16_t slot=(uint16_t)(base+at);
            bool move=uses==1 && src[at]!=slot;
            for(unsigned j=0;move && j<n;++j) if(src[j]==slot) move=false;
            RegBytecode* inst=c11__at(RegBytecode,&b->out->code,b->last_def_code_index);
            if(move && direct_retarget_safe(*inst,slot)) {
                *inst=(*inst&~UINT32_C(0xff00))|((uint32_t)slot<<8);
                b->last_def=slot; src[at]=slot;
            }
        }
        for(unsigned i=0;i<n;++i) temp_mark_busy(b,base+i);
        if(!ensure_reg(b,base+n-1) || !direct_parallel_copy(d,base,src,n,NULL,NULL)) return false;
        *dst=base; return true;
    }
    if(!reuse && !alloc_range(b,(uint16_t)n,&base)) return false;
    for(unsigned i=0;i<n;++i) {
        temp_mark_busy(b,base+i);
        if(!emit_move(b,(uint16_t)(base+i),regs[i])) return false;
    }
    *dst=base; return ensure_reg(b,base+n-1);
}
/* Simultaneous copies preserve cycles and aliases. */
static bool direct_parallel_copy(HirDirect* d,uint16_t base,uint16_t* src,unsigned n,const uint8_t* live,uint16_t* cond) {
    RegBuilder* b=d->b;
    uint8_t pending[REG_MAX_REGISTERS]={0};
    if(n>REG_MAX_REGISTERS || (unsigned)base+n>REG_MAX_REGISTERS) return false;
    unsigned left=0;
    for(unsigned i=0;i<n;++i) { if(live && !live[i]) continue; pending[i]=src[i]!=base+i; left+=pending[i]; }
    if(cond && *cond>=base && *cond<(unsigned)base+n && pending[*cond-base]) {
        uint16_t tmp; if(!alloc_temp(b,&tmp) || !emit_move(b,tmp,*cond)) return false; *cond=tmp;
    }
    while(left) {
        bool progress=false;
        for(unsigned i=0;i<n;++i) {
            if(!pending[i]) continue;
            uint16_t dst=(uint16_t)(base+i); bool blocked=false;
            for(unsigned j=0;j<n;++j) if(pending[j] && src[j]==dst) { blocked=true; break; }
            if(blocked) continue;
            if(!emit_move(b,dst,src[i])) return false;
            pending[i]=0; --left; progress=true;
        }
        if(progress) continue;
        unsigned i=0; while(i<n && !pending[i]) ++i;
        uint16_t dst=(uint16_t)(base+i),tmp;
        if(!alloc_temp(b,&tmp) || !emit_move(b,tmp,dst)) return false;
        for(unsigned j=0;j<n;++j) if(pending[j] && src[j]==dst) src[j]=tmp;
    }
    return true;
}
static bool direct_edge(HirDirect* d,const PyHirValueId* ids,unsigned n,const uint8_t* live,uint16_t* cond) {
    RegBuilder* b=d->b;
    uint16_t src[REG_MAX_REGISTERS];
    if(n>(unsigned)(b->virtual_base-b->stack_base)) return false;
    for(unsigned i=0;i<n;++i) {
        if(live && !live[i]) continue;
        if(!direct_read(d,ids[i],&src[i])) return false;
    }
    return direct_parallel_copy(d,b->stack_base,src,n,live,cond);
}
/* Frame state registers (PyHirBanks): X, and binding j's flag (0: none). */
static uint16_t direct_bank_flag(const HirDirect* d,unsigned index) {
    const PyHirBanks* k=&d->hoist->banks;
    return k->state && ((k->flagged>>index)&1u) ? (uint16_t)(k->state_base+1u+index) : 0;
}
static bool direct_set_bool(HirDirect* d,uint16_t reg,bool value) {
    return emit_raw(d->b,RBC_ABC(RBC_LOAD_BOOL,reg,value?1u:0u,0));
}
/* The register bank is reserved here for a scalar bank (which survives
 * guards and inspection), not for the local EA's guarded forms. */
static bool direct_bank_pinned(const HirDirect* d) {
    const PyHirBanks* k=&d->hoist->banks;
    return k->ops && (k->ops[d->b->source_ip]&PY_HIR_BANK_PIN);
}
/* At function entry: not yet proven clean (X), every binding real (flags). */
static bool direct_prologue(HirDirect* d) {
    const PyHirBanks* k=&d->hoist->banks;
    const PyHirCfg* cfg=d->s->cfg;
    if(!k->state && !d->hoist->count) return true;
    /* The prologue runs once: nothing may jump back to the entry block. */
    for(int32_t j=0;j<cfg->block_count;++j)
        for(unsigned e=0;e<cfg->blocks[j].successor_count;++e)
            if(cfg->blocks[j].successors[e].block==0) return false;
    const int32_t ip=d->b->source_ip;
    d->b->source_ip=-1;
    bool ok=true;
    /* LICM's literals into their pinned registers (no line event, cannot raise). */
    for(unsigned j=0;ok && j<d->hoist->count;++j) {
        const uint16_t pin=(uint16_t)(d->b->hoist_reg+j);
        ok=emit_def(d->b,hir_literal_word(PyHirSource__header(d->b->co,d->hoist->literal_ip[j]),pin),pin,false);
    }
    if(k->state) ok=ok && direct_set_bool(d,k->state_base,true);
    for(unsigned j=0;ok && k->state && j<k->count;++j) {
        const uint16_t flag=direct_bank_flag(d,j);
        if(flag) ok=direct_set_bool(d,flag,true);
    }
    d->b->source_ip=ip;
    d->b->last_def_retargetable=false;
    return ok;
}

/* Scalar banks (PyHirBanks): the binding's components in the bank registers,
 * its slot not written. No guard: the planner proved the frame clean. */
static const PyHirBanks* direct_banks(const HirDirect* d,unsigned* index,unsigned* width) {
    const PyHirBanks* k=&d->hoist->banks;
    if(!k->ops) return NULL;
    const uint8_t bank=k->ops[d->b->source_ip];
    *index=bank&PY_HIR_BANK_INDEX;
    *width=k->width[*index];
    if(!bank || *index>=k->count || !*width || *width>PY_HIR_EA_MAX_WIDTH ||
       d->b->virtual_base+*width>d->b->temp_base || k->slot[*index]>=(unsigned)d->b->co->nlocals) return NULL;
    return k;
}
/* The bank register of operand i of a binding's START (nested tuples,
 * PyHirBanks::shape, take one per item). */
static unsigned direct_bank_offset(const PyHirBanks* k,unsigned index,unsigned i) {
    unsigned off=0;
    for(unsigned j=0;j<i;++j) {
        const unsigned w=(k->shape[index]>>(4u*j))&15u;
        off+=w?w:1u;
    }
    return off;
}
static const uint8_t* direct_param_mask(const HirDirect* d,int32_t k);
static bool direct_terminator(HirDirect* d,int32_t k,const PyHirSsaOp* op,const PyHirValueId* ids,const uint16_t* regs) {
    RegBuilder* b=d->b;
    const PyHirBlock* block=&d->s->cfg->blocks[k];
    const PyHirSsaBlock* sb=&d->s->blocks[k];
    const PyHirSsaEdge* fall=NULL,*taken=NULL; int32_t target=-1,target_block=-1;
    for(unsigned e=0;e<block->successor_count;++e) {
        if(block->successors[e].kind==PY_HIR_EDGE_FALLTHROUGH) fall=&sb->edges[e];
        else if(block->successors[e].kind==PY_HIR_EDGE_BRANCH ||
                (op->opcode==OP_BEGIN_TRY && block->successors[e].kind==PY_HIR_EDGE_HANDLER_ENTRY)) { taken=&sb->edges[e]; target_block=block->successors[e].block; target=d->s->cfg->blocks[target_block].start; }
        else return false;
    }
    if(!taken) return false;
    unsigned n=taken->argument_count;
    const PyHirValueId* a=n?d->s->operands+taken->argument_base:NULL;
    const PyHirValueId* f=fall && fall->argument_count?d->s->operands+fall->argument_base:NULL;
    switch((Opcode)op->opcode) {
        case OP_BEGIN_TRY:
            /* Handler parameters are fresh opaque values backed by the
             * preserved canonical prefix, not ordinary SSA edge arguments. */
            return d->s->control && fall && taken->argument_count<=fall->argument_count &&
                direct_edge(d,f,fall->argument_count,NULL,NULL) &&
                emit_patch(b,RBC_ASBX(RBC_BEGIN_TRY,0,0),target);
        case OP_END_ASYNC_FOR:
            return !fall && direct_edge(d,a,n,NULL,NULL) && emit_patch(b,RBC_ASBX(RBC_END_ASYNC_FOR,0,0),target);
        case OP_JUMP_FORWARD: case OP_LOOP_BREAK: case OP_LOOP_CONTINUE:
            return !fall && direct_edge(d,a,n,direct_param_mask(d,target_block),NULL) && emit_patch(b,RBC_ASBX(RBC_JUMP,0,0),target);
        case OP_POP_JUMP_IF_FALSE: case OP_POP_JUMP_IF_TRUE: {
            uint16_t cond=regs[0];
            return fall && fall->argument_count==n && (!n || !memcmp(a,f,n*sizeof(*a))) &&
                direct_edge(d,a,n,NULL,&cond) && emit_patch(b,RBC_ASBX(op->opcode==OP_POP_JUMP_IF_FALSE?RBC_JUMP_IF_FALSE:RBC_JUMP_IF_TRUE,cond,0),target);
        }
        case OP_JUMP_IF_TRUE_OR_POP: case OP_JUMP_IF_FALSE_OR_POP:
            return fall && n && fall->argument_count+1u==n && a[n-1]==ids[0] &&
                (n==1 || !memcmp(a,f,(n-1)*sizeof(*a))) && direct_edge(d,a,n,NULL,NULL) &&
                emit_patch(b,RBC_ASBX(op->opcode==OP_JUMP_IF_TRUE_OR_POP?RBC_JUMP_IF_TRUE_OR_POP:RBC_JUMP_IF_FALSE_OR_POP,b->stack_base+n-1,0),target);
        case OP_SHORTCUT_IF_FALSE_OR_POP: case OP_POP_JUMP_IF_NOT_MATCH: {
            /* On the taken edge the chained comparison writes False, not
             * the original comparison object. Preserve the middle operand. */
            bool shortcut=op->opcode==OP_SHORTCUT_IF_FALSE_OR_POP;
            unsigned prefix=n-(shortcut && n?1u:0u);
            if(!fall || (shortcut && !n) || fall->argument_count!=n ||
               prefix+2u>(unsigned)(b->virtual_base-b->stack_base) ||
               (prefix && memcmp(a,f,prefix*sizeof(*a)))) return false;
            if(shortcut && (a[prefix]!=op->result_base || f[prefix]!=ids[0])) return false;
            uint16_t src[REG_MAX_REGISTERS];
            for(unsigned i=0;i<prefix;++i) if(!direct_read(d,a[i],&src[i])) return false;
            src[prefix]=regs[0]; src[prefix+1]=regs[1];
            return direct_parallel_copy(d,b->stack_base,src,prefix+2,NULL,NULL) &&
                ensure_reg(b,b->stack_base+prefix+1) &&
                emit_patch(b,RBC_ASBX(shortcut?RBC_SHORTCUT_IF_FALSE_OR_POP:RBC_JUMP_IF_NOT_MATCH,b->stack_base+prefix,0),target);
        }
        case OP_FOR_ITER:
            return fall && fall->argument_count==n+2u && (!n || !memcmp(a,f,n*sizeof(*a))) &&
                f[n]==ids[0] && f[n+1]==op->result_base && direct_edge(d,f,n+1,NULL,NULL) &&
                ensure_reg(b,b->stack_base+n+1) && emit_patch(b,RBC_ASBX(RBC_FOR_ITER,b->stack_base+n,0),target);
        case OP_GUARD_RANGE_LOOP: {
            /* Both edges keep the iterator in the same canonical slot: the
             * fallthrough's refined value is the operand itself. The guard is
             * the virtual guard LOAD_BOOL with the iterator in C (RegVM). */
            const unsigned iter=b->stack_base+n-1u;
            uint16_t guard;
            if(!fall || (d->local_virtual_live && !direct_bank_pinned(d)) || !n || fall->argument_count!=n ||
               a[n-1]!=ids[0] || f[n-1]!=op->result_base ||
               (n>1 && memcmp(a,f,(n-1)*sizeof(*a))) || iter>=255u || !direct_edge(d,a,n,NULL,NULL) ||
               !alloc_temp(b,&guard)) return false;
            b->out->no_jit=true;
            /* The fast copy is entered clean: reset X (PyHirBanks). */
            return emit_def(b,RBC_ABC(RBC_LOAD_BOOL,guard,RBC_BOOL_VIRTUAL_GUARD,iter+1u),guard,false) &&
                emit_patch(b,RBC_ASBX(RBC_JUMP_IF_FALSE,guard,0),target) &&
                (!d->hoist->banks.state || direct_set_bool(d,d->hoist->banks.state_base,false));
        }
        case OP_GUARD_NUMERIC_LOCAL: {
            /* Reads the local's slot itself: an unbound local just fails. A
             * local kept virtual by the local EA would leave a stale slot. */
            uint16_t guard;
            if(!fall || (d->local_virtual_live && !direct_bank_pinned(d)) || fall->argument_count!=n ||
               (n && memcmp(a,f,n*sizeof(*a))) || op->arg>=(unsigned)b->co->nlocals || op->arg>=255u ||
               !direct_edge(d,a,n,NULL,NULL) || !alloc_temp(b,&guard)) return false;
            b->out->no_jit=true;
            return emit_def(b,RBC_ABC(RBC_LOAD_BOOL,guard,RBC_BOOL_NUMERIC_GUARD,op->arg+1u),guard,false) &&
                emit_patch(b,RBC_ASBX(RBC_JUMP_IF_FALSE,guard,0),target);
        }
        case OP_GUARD_RESUME: {
            /* After calls in a fast copy: X set means the frame was inspected
             * or a global event happened (RegVM__force_frame); continue in the
             * generic copy, where every binding is real. Only scalar banks may
             * be virtual here (they survive inspection; the local EA's may not). */
            const PyHirBanks* k=&d->hoist->banks;
            if(!fall || !k->state || (d->local_virtual_live && !direct_bank_pinned(d)) || d->virtual_live ||
               fall->argument_count!=n || (n && memcmp(a,f,n*sizeof(*a))) ||
               !direct_edge(d,a,n,NULL,NULL)) return false;
            b->out->no_jit=true;
            return emit_patch(b,RBC_ASBX(RBC_JUMP_IF_TRUE,k->state_base,0),target);
        }
        case OP_GUARD_TUPLE_LOCAL: {
            /* A local that must hold an exact tuple of `width` numbers (a binding
             * the loop carries over from before it): checked, then unpacked into
             * the scalar bank when planned (PY_HIR_BANK_LOAD), else into
             * temporaries just for the number checks. */
            const unsigned slot=op->arg&255u, width=(op->arg>>8)+1u;
            const PyHirBanks* k=&d->hoist->banks;
            const bool load=k->ops && (k->ops[b->source_ip]&PY_HIR_BANK_LOAD);
            uint16_t guard,base;
            if(!fall || (d->local_virtual_live && !load) || d->virtual_live || fall->argument_count!=n ||
               (n && memcmp(a,f,n*sizeof(*a))) || slot>=(unsigned)b->co->nlocals || slot>=255u ||
               width>PY_HIR_EA_MAX_WIDTH || !direct_edge(d,a,n,NULL,NULL) || !alloc_temp(b,&guard)) return false;
            if(load) {
                unsigned index,bank_width;
                if(!direct_banks(d,&index,&bank_width) || bank_width!=width || k->slot[index]!=slot) return false;
                base=b->virtual_base;
                for(unsigned i=0;i<width;++i) if(!direct_snapshot(d,(uint16_t)(base+i))) return false;
            } else if(!alloc_range(b,(uint16_t)width,&base)) return false;
            b->out->no_jit=true;
            if(!emit_def(b,RBC_ABC(RBC_LOAD_BOOL,guard,RBC_BOOL_TUPLE_GUARD+width-1u,slot+1u),guard,false) ||
               !emit_patch(b,RBC_ASBX(RBC_JUMP_IF_FALSE,guard,0),target) ||
               !ensure_reg(b,(uint16_t)(base+width-1u)) ||
               !emit_raw(b,RBC_ABC(RBC_UNPACK_SEQUENCE,base,slot,width))) return false;
            for(unsigned i=0;i<width;++i)
                if(!emit_def(b,RBC_ABC(RBC_LOAD_BOOL,guard,RBC_BOOL_NUMERIC_GUARD,base+i+1u),guard,false) ||
                   !emit_patch(b,RBC_ASBX(RBC_JUMP_IF_FALSE,guard,0),target)) return false;
            b->last_def_retargetable=false;
            return true;
        }
        case OP_GUARD_CTOR: {
            /* The class about to be constructed (popped on both edges) is the
             * virtual class `arg` (hir_class.h): its construction runs no code. */
            /* `LOAD_GLOBAL __vclass_<id>__; IS`: the builtin is the class while
             * it qualifies, else None (hir_class.h). */
            uint16_t cls=regs[0],guard;
            const unsigned id=PY_HIR_CTOR_ID(op->arg);
            const py_Name name=id?PyHirClass__guard_name((uint8_t)id):NULL;
            int index=-1;
            for(int i=0;name && i<b->co->names.length && index<0;++i)
                if(c11__getitem(py_Name,&b->co->names,i)==name) index=i;
            if(!fall || (d->local_virtual_live && !direct_bank_pinned(d)) || d->virtual_live ||
               fall->argument_count!=n || (n && memcmp(a,f,n*sizeof(*a))) || index<0 || index>0xffff ||
               !direct_edge(d,a,n,NULL,&cls) || !alloc_temp(b,&guard)) return false;
            b->out->no_jit=true;
            return emit_def(b,RBC_ABX(RBC_LOAD_GLOBAL,guard,(uint16_t)index),guard,false) &&
                emit_def(b,RBC_ABC(RBC_IS,guard,cls,guard),guard,false) &&
                emit_patch(b,RBC_ASBX(RBC_JUMP_IF_FALSE,guard,0),target);
        }
        default: return false;
    }
}
static bool direct_block_live(const HirDirect* d,int32_t k) {
    return !d->live_blocks || d->live_blocks[k];
}
static const uint8_t* direct_param_mask(const HirDirect* d,int32_t k) {
    return d->live_params && d->s->cfg->blocks[k].parameter_count
        ? d->live_params+d->s->blocks[k].parameter_base-1u : NULL;
}
static bool direct_edge_live(const HirDirect* d,int32_t k,unsigned e) {
    const PyHirBlock* block=&d->s->cfg->blocks[k];
    if(!direct_block_live(d,block->successors[e].block)) return false;
    if(!d->plan || d->plan[block->end-1].kind!=PY_HIR_FOLD_BRANCH) return true;
    const PyHirSsaOp* op=&d->s->ops[block->end-1];
    bool take=(d->plan[block->end-1].immediate!=0)==
        (op->opcode==OP_POP_JUMP_IF_TRUE || op->opcode==OP_JUMP_IF_TRUE_OR_POP);
    return take==(block->successors[e].kind==PY_HIR_EDGE_BRANCH);
}
static bool direct_copy_edge(HirDirect* d,int32_t k,unsigned e) {
    const PyHirSsaEdge* edge=&d->s->blocks[k].edges[e];
    const uint8_t* mask=direct_param_mask(d,d->s->cfg->blocks[k].successors[e].block);
    return direct_edge(d,edge->argument_count?d->s->operands+edge->argument_base:NULL,edge->argument_count,mask,NULL);
}
static bool direct_real_inputs(const HirDirect* d,int32_t ip) {
    if(d->plan && d->plan[ip].kind!=PY_HIR_KEEP)
        return d->plan[ip].kind==PY_HIR_FOLD_LOCAL_BOOL || d->plan[ip].kind==PY_HIR_VIRTUAL_BUILD ||
               d->plan[ip].kind==PY_HIR_VIRTUAL_MATERIALIZE || d->plan[ip].kind==PY_HIR_VIRTUAL_LOCAL_BUILD ||
               d->plan[ip].kind==PY_HIR_PEA_START || d->plan[ip].kind==PY_HIR_PEA_ACTIVE ||
               d->plan[ip].kind==PY_HIR_PEA_FLUSH || d->plan[ip].kind==PY_HIR_PEA_END;
    switch((Opcode)d->s->ops[ip].opcode) {
        case OP_NO_OP: return false;
        default: return true;
    }
}
/* Common scalar bank followed by a guarded materialization path. The
 * guard is an ordinary register branch for liveness/compaction; only its
 * boolean producer has special checked-interpreter semantics. No virtual
 * local may be visible after the proven kill/return. */
static bool direct_local_build(HirDirect* d,const PyHirSsaOp* op,PyHirRewrite r,const uint16_t* regs) {
    RegBuilder* b=d->b;
    int32_t ip=b->source_ip;
    unsigned width=r.inputs,slot=r.value;
    if(d->virtual_live || !width || width>PY_HIR_EA_MAX_WIDTH ||
       slot>=(unsigned)b->co->nlocals || op->operand_count!=width ||
       b->virtual_base+width>b->temp_base ||
       ip+3>=b->co->source_words.length) return false;
    const PyHirSsaOp* unpack=&d->s->ops[ip+3];
    if(unpack->opcode!=OP_UNPACK_SEQUENCE || unpack->result_count!=width) return false;
    /* Do not introduce a conditional write while an unrelated SSA value
     * still aliases any local. The slow path can execute user iteration. */
    for(unsigned i=0;i<(unsigned)b->co->nlocals;++i) if(d->refs[i]) return false;
    for(unsigned i=0;i<width;++i) temp_mark_busy(b,b->virtual_base+i);
    uint16_t guard;
    b->source_ip=-1;
    if(!alloc_temp(b,&guard) || !emit_def(b,RBC_ABC(RBC_LOAD_BOOL,guard,RBC_BOOL_VIRTUAL_GUARD,0),guard,false)) return false;
    b->source_ip=ip;
    uint16_t src[PY_HIR_EA_MAX_WIDTH];
    memcpy(src,regs,width*sizeof(*src));
    for(unsigned i=0;i<width;++i)
        if(!direct_snapshot(d,(uint16_t)(b->virtual_base+i))) return false;
    if(!direct_parallel_copy(d,b->virtual_base,src,width,NULL,NULL)) return false;
    b->source_ip=-1;
    int32_t branch=b->out->code.length;
    if(!emit_raw(b,RBC_ASBX(RBC_JUMP_IF_TRUE,guard,0))) return false;
    b->source_ip=ip;
    if(!emit_def(b,RBC_ABC(op->opcode==OP_BUILD_TUPLE?RBC_BUILD_TUPLE:RBC_BUILD_LIST,
                            slot,b->virtual_base,width),(uint16_t)slot,false)) return false;
    b->source_ip=ip+3;
    if(!emit_def(b,RBC_ABC(RBC_UNPACK_SEQUENCE,b->virtual_base,slot,width),b->virtual_base,false)) return false;
    /* The next emitted instruction is the first shared scalar store. */
    int32_t offset=b->out->code.length-branch;
    if(offset<=0 || offset>INT16_MAX) return false;
    c11__getitem(RegBytecode,&b->out->code,branch)=RBC_ASBX(RBC_JUMP_IF_TRUE,guard,offset);
    for(unsigned i=0;i<width;++i)
        if(!direct_bind(d,unpack->result_base+i,(uint16_t)(b->virtual_base+width-1-i))) return false;
    b->source_ip=ip;
    d->guarded_local=true;
    b->last_def_retargetable=false;
    return true;
}

/* Guarded scalar bank for a forward virtual local lifetime. Checked paths
 * keep the real binding, and projections execute normal unpacking. */
static bool direct_partial(HirDirect* d,const PyHirSsaOp* op,PyHirRewrite r,const uint16_t* regs) {
    RegBuilder* b=d->b;
    unsigned width=r.inputs,slot=r.value&255u,build=r.value>>8;
    int32_t ip=b->source_ip;
    if(d->virtual_live || !width || width>PY_HIR_EA_MAX_WIDTH || slot>=(unsigned)b->co->nlocals ||
       b->virtual_base+width>b->temp_base || (build!=OP_BUILD_TUPLE && build!=OP_BUILD_LIST)) return false;
    if(r.kind==PY_HIR_PEA_SKIP) return true;
    if(r.kind==PY_HIR_PEA_PROJECT || r.kind==PY_HIR_PEA_START)
        for(unsigned i=0;i<(unsigned)b->co->nlocals;++i) if(d->refs[i]) return false;
    if(d->refs[slot]) return false;
    for(unsigned i=0;i<width;++i) temp_mark_busy(b,b->virtual_base+i);
    uint16_t guard;
    b->source_ip=-1;
    if(!alloc_temp(b,&guard) || !emit_def(b,RBC_ABC(RBC_LOAD_BOOL,guard,RBC_BOOL_VIRTUAL_GUARD,0),guard,false)) return false;
    b->source_ip=ip;
    if(r.kind==PY_HIR_PEA_START || r.kind==PY_HIR_PEA_PROJECT) {
        for(unsigned i=0;i<width;++i) if(!direct_snapshot(d,(uint16_t)(b->virtual_base+i))) return false;
        if(r.kind==PY_HIR_PEA_START) {
            if(op->operand_count!=width) return false;
            uint16_t src[PY_HIR_EA_MAX_WIDTH]; memcpy(src,regs,width*sizeof(*src));
            if(!direct_parallel_copy(d,b->virtual_base,src,width,NULL,NULL)) return false;
        }
    }
    b->source_ip=-1;
    int32_t branch=b->out->code.length;
    bool flush=r.kind==PY_HIR_PEA_FLUSH;
    if(!emit_raw(b,RBC_ASBX(flush?RBC_JUMP_IF_FALSE:RBC_JUMP_IF_TRUE,guard,0))) return false;
    b->source_ip=flush?-1:ip;
    if(r.kind==PY_HIR_PEA_PROJECT) {
        if(op->result_count!=width || !emit_def(b,RBC_ABC(RBC_UNPACK_SEQUENCE,b->virtual_base,slot,width),b->virtual_base,false)) return false;
        for(unsigned i=0;i<width;++i)
            if(!direct_bind(d,op->result_base+i,(uint16_t)(b->virtual_base+width-1-i))) return false;
    } else if(!emit_def(b,RBC_ABC(build==OP_BUILD_TUPLE?RBC_BUILD_TUPLE:RBC_BUILD_LIST,
                                 slot,b->virtual_base,width),(uint16_t)slot,false)) return false;
    int32_t offset=b->out->code.length-branch;
    if(offset<=0 || offset>INT16_MAX) return false;
    c11__getitem(RegBytecode,&b->out->code,branch)=RBC_ASBX(flush?RBC_JUMP_IF_FALSE:RBC_JUMP_IF_TRUE,guard,offset);
    b->source_ip=ip; d->guarded_local=true; b->last_def_retargetable=false;
    return true;
}

/* Materialize the binding into its slot from the bank; with PY_HIR_BANK_COND
 * only if its flag says it is still virtual. The flag becomes True. */
static bool direct_bank_flush(HirDirect* d,uint8_t bank) {
    RegBuilder* b=d->b;
    unsigned index,width;
    const PyHirBanks* k=direct_banks(d,&index,&width);
    if(!k || d->virtual_live) return false;
    const uint16_t slot=k->slot[index], flag=direct_bank_flag(d,index);
    if((bank&PY_HIR_BANK_COND) && !flag) return false;
    if(!direct_snapshot(d,slot)) return false;
    int32_t branch=-1;
    if(bank&PY_HIR_BANK_COND) {
        branch=b->out->code.length;
        if(!emit_raw(b,RBC_ASBX(RBC_JUMP_IF_TRUE,flag,0))) return false;
    }
    if(k->shape[index]) {
        /* Nested tuples: the outer components in a window (each flattened
         * tuple built from its items), then the binding from it. */
        const unsigned outer=k->outer[index];
        uint16_t win;
        if(!outer || !alloc_range(b,(uint16_t)outer,&win) || !ensure_reg(b,(uint16_t)(win+outer-1u))) return false;
        for(unsigned i=0;i<outer;++i) {
            const unsigned off=direct_bank_offset(k,index,i),w=(k->shape[index]>>(4u*i))&15u;
            const RegBytecode word=k->cls[index] && i==1 ? RBC_ABC(RBC_LOAD_NIL,win+i,0,0)
                : w ? RBC_ABC(RBC_BUILD_TUPLE,win+i,b->virtual_base+off,w)
                    : RBC_ABC(RBC_MOVE,win+i,b->virtual_base+off,0);
            if(!emit_raw(b,word)) return false;
        }
        if(k->cls[index] ? !emit_raw(b,RBC_ABC(RBC_CALL,win,outer-2u,0)) ||
                           !emit_def(b,RBC_ABC(RBC_MOVE,slot,win,0),slot,false)
                         : !emit_def(b,RBC_ABC(k->list[index]?RBC_BUILD_LIST:RBC_BUILD_TUPLE,slot,win,outer),slot,false))
            return false;
        if(k->cls[index] && outer>b->out->max_call_window) b->out->max_call_window=(uint16_t)outer;
    } else if(k->cls[index]) {
        /* An instance: call its class again with the fields' current values
         * (hir_class.h). The window is the bank: only calls of Python
         * functions lend theirs (inplace_calls), and this one calls a class. */
        if(width<2u || !emit_raw(b,RBC_ABC(RBC_LOAD_NIL,b->virtual_base+1u,0,0)) ||
           !emit_raw(b,RBC_ABC(RBC_CALL,b->virtual_base,width-2u,0)) ||
           !emit_def(b,RBC_ABC(RBC_MOVE,slot,b->virtual_base,0),slot,false)) return false;
        if(width>b->out->max_call_window) b->out->max_call_window=(uint16_t)width;
    } else if(!emit_def(b,RBC_ABC(k->list[index]?RBC_BUILD_LIST:RBC_BUILD_TUPLE,slot,b->virtual_base,width),slot,false))
        return false;
    if(flag && !direct_set_bool(d,flag,true)) return false;
    if(branch>=0) {
        const int32_t offset=b->out->code.length-branch;
        c11__getitem(RegBytecode,&b->out->code,branch)=RBC_ASBX(RBC_JUMP_IF_TRUE,flag,offset);
    }
    b->last_def_retargetable=false;
    return true;
}
/* Copy operands into the bank: operand i (mask bit i) to register
 * base + dst[i]. The one the previous instruction computed is written in place. */
static bool direct_bank_copy(HirDirect* d,unsigned n,uint16_t mask,const uint16_t* regs,const uint8_t* dst);
/* r.value: the components to copy (the others are overwritten unread, or a
 * nested tuple's BUILD already placed them). */
static bool direct_scalar_start(HirDirect* d,const PyHirSsaOp* op,PyHirRewrite r,const uint16_t* regs) {
    unsigned index,width;
    if(!direct_banks(d,&index,&width) || d->virtual_live) return false;
    const PyHirBanks* k=&d->hoist->banks;
    if(op->operand_count!=k->outer[index] || op->operand_count>PY_HIR_EA_MAX_WIDTH) return false;
    uint8_t dst[PY_HIR_EA_MAX_WIDTH];
    for(unsigned i=0;i<op->operand_count;++i) dst[i]=(uint8_t)direct_bank_offset(k,index,i);
    if(!direct_bank_copy(d,op->operand_count,r.value,regs,dst)) return false;
    const uint16_t flag=direct_bank_flag(d,index);
    if(flag && !direct_set_bool(d,flag,false)) return false;
    d->b->last_def_retargetable=false;
    return true;
}
static bool direct_bank_copy(HirDirect* d,unsigned count,uint16_t mask,const uint16_t* regs,const uint8_t* dst) {
    RegBuilder* b=d->b;
    unsigned width=0;
    for(unsigned i=0;i<count;++i) if(dst[i]+1u>width) width=dst[i]+1u;
    if(width>PY_HIR_EA_MAX_WIDTH) return false;
    uint16_t src[PY_HIR_EA_MAX_WIDTH];
    uint8_t copy[PY_HIR_EA_MAX_WIDTH];
    unsigned n=0;
    for(unsigned i=0;i<width;++i) { copy[i]=0; src[i]=(uint16_t)(b->virtual_base+i); }
    for(unsigned i=0;i<count;++i) {
        if(!((mask>>i)&1u)) continue;
        copy[dst[i]]=1;
        src[dst[i]]=regs[i];
    }
    if(b->last_def_retargetable && b->last_def>=b->alloc_base && !d->refs[b->last_def]) {
        for(unsigned i=0;i<width;++i) {
            const uint16_t reg=(uint16_t)(b->virtual_base+i);
            if(!copy[i] || src[i]!=b->last_def || d->refs[reg]) continue;
            bool clash=false;
            for(unsigned j=0;j<width;++j) clash|=j!=i && copy[j] && (src[j]==reg || src[j]==src[i]);
            if(clash) break;
            RegBytecode* inst=c11__at(RegBytecode,&b->out->code,b->last_def_code_index);
            *inst=(*inst&~UINT32_C(0xff00))|((uint32_t)reg<<8);
            b->last_def=reg;
            src[i]=reg;
            if(!ensure_reg(b,reg)) return false;
            break;
        }
    }
    for(unsigned i=0;i<width;++i) {
        if(copy[i] && src[i]!=b->virtual_base+i && !direct_snapshot(d,(uint16_t)(b->virtual_base+i))) return false;
        n+=copy[i];
    }
    if(n && !direct_parallel_copy(d,b->virtual_base,src,width,copy,NULL)) return false;
    b->last_def_retargetable=false;
    return true;
}
/* p[k] = v: v goes into bank register k, retargeting v's definition when it
 * is the dying result of the previous instruction. */
static bool direct_scalar_store(HirDirect* d,const PyHirSsaOp* op,PyHirRewrite r) {
    RegBuilder* b=d->b;
    unsigned index,width;
    if(!direct_banks(d,&index,&width) || op->operand_count!=(op->opcode==OP_STORE_ATTR?2u:3u) || r.immediate<0 ||
       (unsigned)r.immediate>=width) return false;
    const PyHirValueId v=d->s->operands[op->operand_base];
    const uint16_t dst=(uint16_t)(b->virtual_base+(unsigned)r.immediate);
    uint16_t reg;
    if(!direct_read(d,v,&reg) || !direct_consume(d,v)) return false;
    if(reg==dst) return true;
    if(!direct_snapshot(d,dst)) return false;
    if(b->last_def_retargetable && b->last_def==reg && reg>=b->alloc_base && !d->refs[reg] &&
       !direct_pinned_bank(d,reg)) {
        RegBytecode* inst=c11__at(RegBytecode,&b->out->code,b->last_def_code_index);
        *inst=(*inst&~UINT32_C(0xff00))|((uint32_t)dst<<8);
        b->last_def=dst;
        if(!ensure_reg(b,dst)) return false;
    } else if(!emit_move(b,dst,reg)) return false;
    b->last_def_retargetable=false;
    return true;
}

static bool direct_materialize(HirDirect* d,const PyHirSsaOp* op,PyHirRewrite r) {
    RegBuilder* b=d->b;
    unsigned width=r.inputs;
    if(!d->virtuals || !width || width!=d->virtual_live || op->operand_count!=1 ||
       (r.value!=OP_BUILD_TUPLE && r.value!=OP_BUILD_LIST)) return false;
    PyHirValueId id=d->s->operands[op->operand_base];
    if(d->virtuals[id]!=width || d->values[id].uses!=1) return false;
    uint16_t dst;
    if(!alloc_temp(b,&dst) || !emit_def(b,RBC_ABC(r.value==OP_BUILD_TUPLE?RBC_BUILD_TUPLE:RBC_BUILD_LIST,
                                                  dst,b->virtual_base,width),dst,true) ||
       !direct_bind(d,id,dst)) return false;
    d->virtual_live=0;
    return true;
}

static bool direct_rewrite(HirDirect* d,int32_t k,const PyHirSsaOp* op,PyHirRewrite r,const uint16_t* regs) {
    RegBuilder* b=d->b;
    b->last_def_retargetable=false;
    switch(r.kind) {
        case PY_HIR_DROP_VALUE: case PY_HIR_DROP_STORE: case PY_HIR_VIRTUAL_LOCAL_SKIP: return true;
        case PY_HIR_VIRTUAL_LOCAL_BUILD: return direct_local_build(d,op,r,regs);
        case PY_HIR_SCALAR_PROJECT: {
            unsigned index,width;
            return direct_banks(d,&index,&width) && op->result_count==1 && r.immediate>=0 &&
                (unsigned)r.immediate<width && direct_bind(d,op->result_base,(uint16_t)(b->virtual_base+(unsigned)r.immediate));
        }
        case PY_HIR_PEA_START: case PY_HIR_PEA_SKIP: case PY_HIR_PEA_PROJECT:
            return direct_partial(d,op,r,regs);
        case PY_HIR_REUSE_HOIST:
            return r.immediate>=0 && (unsigned)r.immediate<d->hoist->count &&
                b->hoist_reg+d->hoist->count<=b->alloc_base && op->result_count==1 &&
                direct_bind(d,op->result_base,(uint16_t)(b->hoist_reg+(unsigned)r.immediate));
        case PY_HIR_VIRTUAL_BUILD: {
            unsigned width=r.inputs;
            if(!d->virtuals || d->virtual_live || !width || width>PY_HIR_EA_MAX_WIDTH ||
               op->operand_count!=width || op->result_count!=1 || d->virtuals[op->result_base]!=width ||
               b->virtual_base+width>b->temp_base) return false;
            uint16_t src[PY_HIR_EA_MAX_WIDTH];
            memcpy(src,regs,width*sizeof(*src));
            for(unsigned i=0;i<width;++i) temp_mark_busy(b,b->virtual_base+i);
            for(unsigned i=0;i<width;++i)
                if(!direct_snapshot(d,(uint16_t)(b->virtual_base+i))) return false;
            int32_t first=b->out->code.length;
            if(!direct_parallel_copy(d,b->virtual_base,src,width,NULL,NULL)) return false;
            if(first==b->out->code.length && !emit_raw(b,RBC_ABC(RBC_MOVE,b->virtual_base,b->virtual_base,0))) return false;
            d->virtual_live=(uint8_t)width;
            b->last_def_retargetable=false;
            return true;
        }
        case PY_HIR_VIRTUAL_PEEK: case PY_HIR_VIRTUAL_UNPACK: {
            unsigned width=r.inputs;
            if(!d->virtuals || !width || width!=d->virtual_live || op->operand_count!=1 ||
               op->result_count!=width || d->virtuals[d->s->operands[op->operand_base]]!=width) return false;
            for(unsigned i=0;i<width;++i)
                if(!direct_bind(d,op->result_base+i,(uint16_t)(b->virtual_base+width-1-i))) return false;
            if(r.kind==PY_HIR_VIRTUAL_UNPACK) d->virtual_live=0;
            return true;
        }
        case PY_HIR_REUSE_VALUE: {
            PyHirValueId source=r.value;
            uint16_t reg;
            return op->result_count==1 && direct_read(d,source,&reg) &&
                direct_bind(d,op->result_base,reg) && direct_consume(d,source);
        }
        case PY_HIR_REUSE_LOCAL:
            return op->result_count==1 && r.value<(unsigned)b->co->nlocals &&
                direct_bind(d,op->result_base,r.value);
        case PY_HIR_FOLD_BRANCH: {
            const PyHirBlock* block=&d->s->cfg->blocks[k];
            for(unsigned e=0;e<block->successor_count;++e) {
                if(!direct_edge_live(d,k,e)) continue;
                int32_t target=d->s->cfg->blocks[block->successors[e].block].start;
                return direct_copy_edge(d,k,e) && emit_patch(b,RBC_ASBX(RBC_JUMP,0,0),target);
            }
            return false;
        }
        case PY_HIR_FOLD_BOOL: case PY_HIR_FOLD_I16: case PY_HIR_FOLD_LOCAL_BOOL: {
            uint16_t dst;
            if(r.kind==PY_HIR_FOLD_LOCAL_BOOL && regs[0]>=b->co->nlocals) return false;
            if(!alloc_temp(b,&dst)) return false;
            RegBytecode word=r.kind==PY_HIR_FOLD_I16?RBC_ASBX(RBC_LOAD_I16,dst,r.immediate):
                RBC_ABC(RBC_LOAD_BOOL,dst,r.immediate!=0,r.kind==PY_HIR_FOLD_LOCAL_BOOL?regs[0]+1u:0u);
            return op->result_count==1 && emit_def(b,word,dst,true) && direct_bind(d,op->result_base,dst);
        }
        default: return false;
    }
}
/* A constructor guard an entry guard covers, which SCCP proved (no effects):
 * it and the load of its class emit nothing (hir_class.h). */
static bool direct_covered_guard(const PyHirSsa* s,int32_t ip) {
    const PyHirSsaOp* op=&s->ops[ip];
    return s->cfg->range_guards && op->opcode==OP_GUARD_CTOR && (op->arg&PY_HIR_CTOR_COVERED) && op->effects==0 && op->operand_count==1;
}
static bool direct_covered_load(const PyHirSsa* s,int32_t ip) {
    const PyHirSsaOp* op=&s->ops[ip];
    return s->cfg->range_guards && (op->opcode==OP_LOAD_GLOBAL || op->opcode==OP_LOAD_NONLOCAL) && op->result_count==1 &&
        ip+1<s->cfg->source->source_words.length && direct_covered_guard(s,ip+1) &&
        s->operands[s->ops[ip+1].operand_base]==op->result_base;
}
static bool direct_op(HirDirect* d,int32_t k,const PyHirSsaOp* op) {
    RegBuilder* b=d->b; Opcode opcode=(Opcode)op->opcode;
    const PyHirValueId* ids=op->operand_count?d->s->operands+op->operand_base:NULL;
    uint16_t r[REG_MAX_REGISTERS],dst=HIR_DEAD_REG;
    if(op->operand_count>REG_MAX_REGISTERS) return false;
    unsigned kind=d->plan?d->plan[b->source_ip].kind:PY_HIR_KEEP;
    const uint8_t bank=d->hoist->banks.ops?d->hoist->banks.ops[b->source_ip]:0;
    d->local_virtual_live=kind>=PY_HIR_PEA_START && kind<=PY_HIR_PEA_END?d->plan[b->source_ip].inputs:
        (bank&PY_HIR_BANK_PIN)?d->hoist->banks.width[bank&PY_HIR_BANK_INDEX]:0;
    if(d->local_virtual_live && d->virtual_live) return false;
    direct_reset(d);
    if(d->s->control) {
        const PyHirControlOp* state=&d->s->control->ops[b->source_ip];
        if(state->resume_ip>=0) {
            for(int32_t i=0;i<state->resume_depth;++i) {
                PyHirValueId id=d->s->control->resume_operands[state->resume_operand_base+(unsigned)i];
                uint16_t reg;
                if(!direct_read(d,id,&reg)) return false;
                if(reg<b->stack_base && !direct_snapshot(d,reg)) return false;
                if(!direct_consume(d,id)) return false;
            }
        }
    }
    if((bank&PY_HIR_BANK_FLUSH) && !direct_bank_flush(d,bank)) return false;
    /* Neither emits a dispatch nor binds a value: keep the retargetable
     * definition for a following scalar store. */
    if(kind==PY_HIR_SCALAR_SKIP) return true;
    /* Its only successor that runs is the next block: its fallthrough. */
    if(direct_covered_load(d->s,b->source_ip)) return true;
    if(direct_covered_guard(d->s,b->source_ip)) {
        const PyHirSsaEdge* fall=NULL;
        const PyHirBlock* block=&d->s->cfg->blocks[k];
        for(unsigned e=0;e<block->successor_count;++e)
            if(block->successors[e].kind==PY_HIR_EDGE_FALLTHROUGH) fall=&d->s->blocks[k].edges[e];
        return fall && b->source_ip==block->end-1 && direct_copy_edge(d,k,(unsigned)(fall-d->s->blocks[k].edges));
    }
    if(kind==PY_HIR_SCALAR_STORE) return direct_scalar_store(d,op,d->plan[b->source_ip]);
    if(kind==PY_HIR_SCALAR_CLASS) {
        /* A virtual construction's class, into bank register 0; the CALL
         * (PY_HIR_SCALAR_START) does not read it as an operand. */
        unsigned index,width;
        const uint16_t dst=b->virtual_base;
        if(!direct_banks(d,&index,&width) || !d->hoist->banks.cls[index] || op->result_count!=1 ||
           (opcode!=OP_LOAD_GLOBAL && opcode!=OP_LOAD_NONLOCAL) || !direct_snapshot(d,dst)) return false;
        return emit_def(b,RBC_ABX(opcode==OP_LOAD_GLOBAL?RBC_LOAD_GLOBAL:RBC_LOAD_NONLOCAL,dst,op->arg),dst,false);
    }
    if(kind==PY_HIR_SCALAR_INNER) {
        /* A nested tuple's BUILD: its items into the bank from register immediate. */
        const PyHirRewrite rs=d->plan[b->source_ip];
        const unsigned offset=rs.value&15u,items=rs.value>>4;
        unsigned index,width;
        uint8_t dst[PY_HIR_EA_MAX_WIDTH];
        if(!direct_banks(d,&index,&width) || !op->operand_count || op->operand_count!=rs.inputs ||
           op->operand_count>PY_HIR_EA_MAX_WIDTH || offset+op->operand_count>width) return false;
        for(unsigned i=0;i<op->operand_count;++i) {
            r[i]=HIR_DEAD_REG;
            if(((items>>i)&1u) && (!direct_read(d,ids[i],&r[i]) || !direct_consume(d,ids[i]))) return false;
            dst[i]=(uint8_t)(offset+i);
        }
        d->guarded_local=true;
        return direct_bank_copy(d,op->operand_count,(uint16_t)items,r,dst);
    }
    if(kind==PY_HIR_SCALAR_START) {
        const PyHirRewrite rs=d->plan[b->source_ip];
        if(op->operand_count>PY_HIR_EA_MAX_WIDTH) return false;
        for(unsigned i=0;i<op->operand_count;++i) {
            r[i]=HIR_DEAD_REG;
            if(((rs.value>>i)&1u) && (!direct_read(d,ids[i],&r[i]) || !direct_consume(d,ids[i]))) return false;
        }
        d->guarded_local=true;
        return direct_scalar_start(d,op,rs,r);
    }
    bool materialize=d->plan && d->plan[b->source_ip].kind==PY_HIR_VIRTUAL_MATERIALIZE;
    if(materialize && !direct_materialize(d,op,d->plan[b->source_ip])) return false;
    if(direct_real_inputs(d,b->source_ip)) {
        for(unsigned i=0;i<op->operand_count;++i) if(!direct_read(d,ids[i],&r[i])) return false;
        for(unsigned i=0;i<op->operand_count;++i) if(!direct_consume(d,ids[i])) return false;
    }
    if(kind==PY_HIR_PEA_FLUSH && !direct_partial(d,op,d->plan[b->source_ip],r)) return false;
    if(kind==PY_HIR_PEA_FLUSH || kind==PY_HIR_PEA_END) d->local_virtual_live=0;
    if(kind!=PY_HIR_KEEP && !materialize && kind!=PY_HIR_PEA_ACTIVE && kind!=PY_HIR_PEA_FLUSH && kind!=PY_HIR_PEA_END)
        return direct_rewrite(d,k,op,d->plan[b->source_ip],r);
    if(is_binary_opcode(opcode) || opcode==OP_IS_OP || opcode==OP_CONTAINS_OP) {
        if(!direct_result(d,r[0],r[1],&dst) || !emit_def(b,RBC_ABC(binary_reg_opcode(opcode,op->arg),dst,r[0],r[1]),dst,true)) return false;
    } else switch(opcode) {
        case OP_NO_OP: case OP_CAPTURE_NAME: case OP_CAPTURE_SCOPE:
            return !op->operand_count && !op->result_count;
        case OP_MAKE_CELL:
            return direct_snapshot(d, op->arg) && emit_raw(b, RBC_ABC(RBC_MAKE_CELL, op->arg, 0, 0));
        case OP_LOAD_DEREF:
            if(!alloc_temp(b, &dst) || !emit_def(b, RBC_ABX(RBC_LOAD_DEREF, dst, op->arg), dst, false)) return false;
            break;
        case OP_STORE_DEREF: return emit_raw(b, RBC_ABX(RBC_STORE_DEREF, r[0], op->arg));
        case OP_DELETE_DEREF: return emit_raw(b, RBC_ABC(RBC_DELETE_DEREF, op->arg, 0, 0));
        case OP_STORE_CLOSURE: return emit_raw(b, RBC_ABX(RBC_STORE_CLOSURE, r[0], op->arg));
        case OP_SAVE_RETURN:
            if(!alloc_temp(b,&dst) || !emit_def(b,RBC_ABC(RBC_MOVE,dst,r[0],0),dst,false)) return false;
            break;
        case OP_LOAD_FAST:
            if(op->arg>=b->co->nlocals) return false;
            if(!PyHirCfg__read_bound(&b->analysis,b->source_ip))
                if(!emit_raw(b,RBC_ABC(RBC_CHECK_BOUND,op->arg,0,0))) return false;
            dst=op->arg; break;
        case OP_STORE_FAST:
            if(op->arg>=b->co->nlocals || !direct_snapshot(d,op->arg)) return false;
            if(b->last_def_retargetable && b->last_def==r[0] && r[0]>=b->alloc_base && !d->refs[r[0]]) {
                RegBytecode* inst=c11__at(RegBytecode,&b->out->code,b->last_def_code_index);
                *inst=(*inst&~UINT32_C(0xff00))|((uint32_t)op->arg<<8); b->last_def=op->arg; return true;
            }
            return emit_move(b,op->arg,r[0]);
        case OP_STORE_GLOBAL: case OP_STORE_NAME:
            if(opcode==OP_STORE_GLOBAL) {
                b->stored_global_ip=b->source_ip;
                b->stored_global_line=PyHirSource__location(b->co, b->source_ip).lineno;
                b->stored_global_name=op->arg; b->stored_global_reg=r[0];
            }
            return emit_raw(b,RBC_ABX(opcode==OP_STORE_GLOBAL?RBC_STORE_GLOBAL:RBC_STORE_NAME,r[0],op->arg));
        case OP_END_CLASS: case OP_STORE_CLASS_ATTR: case OP_ADD_CLASS_ANNOTATION:
            return emit_raw(b,RBC_ABX(opcode==OP_END_CLASS?RBC_END_CLASS:
                opcode==OP_STORE_CLASS_ATTR?RBC_STORE_CLASS_ATTR:RBC_ADD_CLASS_ANNOTATION,r[0],op->arg));
        case OP_BEGIN_CLASS: {
            /* curr_class points into the frame, so the class must occupy its
             * canonical operand slot until END_CLASS, even across branches. */
            int32_t depth=b->analysis.depth[b->source_ip];
            if(!d->s->control || depth<1 || (unsigned)depth>(unsigned)(b->virtual_base-b->stack_base)) return false;
            dst=(uint16_t)(b->stack_base+depth-1);
            if(!direct_snapshot(d,dst) || !emit_move(b,dst,r[0]) ||
               !emit_def(b,RBC_ABX(RBC_BEGIN_CLASS,dst,op->arg),dst,false)) return false;
            break;
        }
        case OP_DELETE_GLOBAL: case OP_DELETE_NAME:
            return emit_raw(b,RBC_ABX(opcode==OP_DELETE_GLOBAL?RBC_DELETE_GLOBAL:RBC_DELETE_NAME,0,op->arg));
        case OP_PRINT_EXPR: case OP_POP_IMPORT_STAR:
            return emit_raw(b,RBC_ABC(opcode==OP_PRINT_EXPR?RBC_PRINT_EXPR:RBC_IMPORT_STAR,r[0],0,0));
        case OP_DELETE_FAST: return op->arg<b->co->nlocals && direct_snapshot(d,op->arg) && emit_raw(b,RBC_ABX(RBC_DELETE_FAST,op->arg,0));
        case OP_LOAD_CONST: case OP_LOAD_SMALL_INT: case OP_LOAD_NONE: case OP_LOAD_TRUE: case OP_LOAD_FALSE:
        case OP_LOAD_ELLIPSIS: case OP_LOAD_NULL: case OP_LOAD_NAME_AS_INT: case OP_LOAD_GLOBAL:
        case OP_LOAD_NONLOCAL: case OP_LOAD_NAME: case OP_LOAD_FUNCTION: case OP_BUILD_BYTES: case OP_IMPORT_PATH: case OP_LOAD_CLASS_GLOBAL: {
            /* Same policy as the compatibility emitter: the load right after
             * the store reuses its register; further chained reads only while
             * the whole chain stays on one line (tracing may rebind it). */
            if(opcode==OP_LOAD_GLOBAL && b->stored_global_ip==b->source_ip-1 &&
               b->stored_global_name==op->arg && !b->analysis.leader[b->source_ip] &&
               (PyHirSource__header(b->co,b->stored_global_ip).opcode==OP_STORE_GLOBAL ||
                (b->stored_global_line==PyHirSource__location(b->co,b->stored_global_ip).lineno &&
                 b->stored_global_line==PyHirSource__location(b->co,b->source_ip).lineno))) {
                b->stored_global_ip=b->source_ip; dst=b->stored_global_reg; break;
            }
            if(!alloc_temp(b,&dst)) return false;
            RegBytecode word;
            switch(opcode) {
                case OP_LOAD_NULL: word=RBC_ABC(RBC_LOAD_NIL,dst,0,0); break;
                case OP_LOAD_NAME_AS_INT: word=RBC_ABX(RBC_LOAD_NAME_INT,dst,op->arg); break;
                case OP_LOAD_GLOBAL: word=RBC_ABX(RBC_LOAD_GLOBAL,dst,op->arg); break;
                case OP_LOAD_NONLOCAL: word=RBC_ABX(RBC_LOAD_NONLOCAL,dst,op->arg); break;
                case OP_LOAD_NAME: word=RBC_ABX(RBC_LOAD_NAME,dst,op->arg); break;
                case OP_LOAD_FUNCTION: word=RBC_ABX(RBC_LOAD_FUNCTION,dst,op->arg); break;
                case OP_BUILD_BYTES: word=RBC_ABX(RBC_BUILD_BYTES,dst,op->arg); break;
                case OP_IMPORT_PATH: word=RBC_ABX(RBC_IMPORT_PATH,dst,op->arg); break;
                case OP_LOAD_CLASS_GLOBAL: word=RBC_ABX(RBC_LOAD_CLASS_GLOBAL,dst,op->arg); break;
                default: word=hir_literal_word((PyHirSourceHeader){op->opcode,op->arg,-1},dst); break;
            }
            if(!emit_def(b,word,dst,true)) return false;
            break;
        }
        case OP_UNARY_NEGATIVE: case OP_UNARY_NOT: case OP_UNARY_INVERT: case OP_UNARY_POSITIVE: case OP_GET_ITER: {
            RegOpcode rop=opcode==OP_UNARY_NEGATIVE?RBC_NEG:opcode==OP_UNARY_NOT?RBC_NOT:opcode==OP_UNARY_INVERT?RBC_INVERT:
                          opcode==OP_UNARY_POSITIVE?RBC_POS:RBC_GET_ITER;
            if(!direct_result(d,r[0],HIR_DEAD_REG,&dst) || !emit_def(b,RBC_ABC(rop,dst,r[0],0),dst,true)) return false;
            break;
        }
        case OP_UNARY_STAR:
            if(op->arg>255 || !alloc_temp(b,&dst) || !emit_def(b,RBC_ABC(RBC_UNARY_STAR,dst,r[0],op->arg),dst,true)) return false;
            break;
        case OP_BUILD_IMAG:
            if(!direct_inplace(d,r[0],1,&dst) || !emit_def(b,RBC_ABC(RBC_BUILD_IMAG,dst,0,0),dst,false)) return false;
            break;
        case OP_MATCH_PATTERN:
            if(!alloc_temp(b,&dst) || !emit_def(b,RBC_ABC(RBC_MATCH_PATTERN,dst,r[0],r[1]),dst,true)) return false;
            break;
        case OP_LOAD_ATTR: case OP_LOAD_SELF_ATTR: case OP_LOAD_METHOD: {
            uint16_t src=opcode==OP_LOAD_SELF_ATTR?0:r[0];
            if(opcode==OP_LOAD_SELF_ATTR && (!b->co->nlocals || (!PyHirCfg__read_bound(&b->analysis,b->source_ip) && !emit_raw(b,RBC_ABC(RBC_CHECK_BOUND,0,0,0))))) return false;
            const uint16_t width=opcode==OP_LOAD_METHOD?2:1;
#if TINYPY_REG_THREE_ADDRESS
            /* Name a live or local object directly instead of copying it into
             * the in-place operand. Unlike the in-place form, the result of
             * LOAD_ATTR can then be retargeted by a following STORE_FAST. */
            if(op->arg<=RBC_ATTR3_MAX_NAME && src<=RBC_ATTR3_MAX_OBJECT && !direct_reusable(d,src,width)) {
                if(!alloc_range(b,width,&dst) ||
                   !emit_def(b,RBC_ATTR3(width==2?RBC_LOAD_METHOD:RBC_LOAD_ATTR,dst,op->arg,src),dst,width==1)) return false;
                break;
            }
#endif
            if(op->arg>RBC_ATTR_MAX_INPLACE_NAME) return false;
            if(!direct_inplace(d,src,width,&dst) || !emit_def(b,RBC_ABX(width==2?RBC_LOAD_METHOD:RBC_LOAD_ATTR,dst,op->arg),dst,false)) return false;
            break;
        }
        case OP_LOAD_SUBSCR: if(!alloc_temp(b,&dst) || !emit_def(b,RBC_ABC(RBC_LOAD_SUBSCR,dst,r[0],r[1]),dst,true)) return false; break;
        case OP_STORE_SUBSCR: return emit_raw(b,RBC_ABC(RBC_STORE_SUBSCR,r[0],r[1],r[2]));
        case OP_DELETE_SUBSCR: return emit_raw(b,RBC_ABC(RBC_DELETE_SUBSCR,r[0],r[1],0));
        case OP_BUILD_TUPLE: case OP_BUILD_LIST: case OP_BUILD_SET: case OP_BUILD_STRING: case OP_BUILD_DICT: {
            unsigned count=op->arg, n=opcode==OP_BUILD_DICT?2u*count:count;
            uint16_t base;
            if(count>255 || n!=op->operand_count || !direct_window(d,r,n,&base) || !alloc_temp(b,&dst)) return false;
            RegOpcode rop=opcode==OP_BUILD_TUPLE?RBC_BUILD_TUPLE:opcode==OP_BUILD_LIST?RBC_BUILD_LIST:
                          opcode==OP_BUILD_SET?RBC_BUILD_SET:opcode==OP_BUILD_STRING?RBC_BUILD_STRING:RBC_BUILD_DICT;
            if(!emit_def(b,RBC_ABC(rop,dst,base,count),dst,true)) return false;
            break;
        }
        case OP_UNPACK_SEQUENCE: {
            unsigned n=op->arg;
            if(n>255 || op->result_count!=n || !alloc_range(b,(uint16_t)n,&dst) ||
               !emit_def(b,RBC_ABC(RBC_UNPACK_SEQUENCE,dst,r[0],n),dst,false)) return false;
            /* Unpacking places the first item at the top of the legacy
             * operand order; SSA result IDs follow bottom-to-top order. */
            for(unsigned i=0;i<n;++i)
                if(!direct_bind(d,op->result_base+i,(uint16_t)(dst+n-1-i))) return false;
            return true;
        }
        case OP_UNPACK_EX: {
            unsigned prefix=op->arg&255u,suffix=op->arg>>8,n=prefix+suffix+1u;
            if(n>255 || op->result_count!=n || !alloc_range(b,(uint16_t)n,&dst) ||
               !emit_def(b,RBC_ABC(RBC_MOVE,dst,r[0],0),dst,false) ||
               !emit_raw(b,RBC_ABC(RBC_UNPACK_EX,dst,suffix,prefix))) return false;
            for(unsigned i=0;i<n;++i)
                if(!direct_bind(d,op->result_base+i,(uint16_t)(dst+n-1-i))) return false;
            return true;
        }
        case OP_BUILD_SLICE:
            if(!alloc_range(b,3,&dst) || !emit_move(b,dst,r[0]) || !emit_move(b,dst+1,r[1]) ||
               !emit_move(b,dst+2,r[2]) || !emit_def(b,RBC_ABC(RBC_BUILD_SLICE,dst,0,0),dst,false)) return false;
            break;
        case OP_FORMAT_STRING:
            if(!direct_inplace(d,r[0],1,&dst) || !emit_def(b,RBC_ABX(RBC_FORMAT_STRING,dst,op->arg),dst,false)) return false;
            break;
        case OP_STORE_ATTR: case OP_STORE_SELF_ATTR: {
            if(opcode==OP_STORE_SELF_ATTR) {
                if(!b->co->nlocals) return false;
                if(!PyHirCfg__read_bound(&b->analysis,b->source_ip) && !emit_raw(b,RBC_ABC(RBC_CHECK_BOUND,0,0,0))) return false;
                r[1]=0;
            }
#if TINYPY_REG_THREE_ADDRESS
            /* Value in A, object named by C: no contiguous window to build. */
            if(op->arg<=RBC_ATTR3_MAX_NAME && r[1]<=RBC_ATTR3_MAX_OBJECT)
                return emit_raw(b,RBC_ATTR3(RBC_STORE_ATTR,r[0],op->arg,r[1]));
#endif
            if(op->arg>RBC_ATTR_MAX_INPLACE_NAME) return false;
            return direct_window(d,r,2,&dst) && emit_raw(b,RBC_ABX(RBC_STORE_ATTR,dst,op->arg));
        }
        case OP_DELETE_ATTR: return emit_raw(b,RBC_ABX(RBC_DELETE_ATTR,r[0],op->arg));
        case OP_LIST_APPEND: case OP_SET_ADD:
            return emit_raw(b,RBC_ABC(opcode==OP_LIST_APPEND?RBC_LIST_APPEND:RBC_SET_ADD,r[0],r[2],0));
        case OP_DICT_ADD: return emit_raw(b,RBC_ABC(RBC_DICT_ADD,r[0],r[2],r[3]));
        case OP_CALL: case OP_CALL_VARGS: {
            unsigned argc=op->arg&255u,kw=op->arg>>8,n=2+argc+2*kw;
            if(n!=op->operand_count || !direct_window(d,r,n,&dst)) return false;
            if(n>b->out->max_call_window) b->out->max_call_window=(uint16_t)n;
            bool lend=opcode==OP_CALL && !kw && dst>=b->temp_base;
            for(unsigned i=dst;lend && i<b->max_reg_plus_one;++i) if(d->refs[i]) lend=false;
            if(lend) {
                if(!b->out->inplace_calls) {
                    b->out->inplace_calls=py_malloc((size_t)b->co->source_words.length);
                    if(!b->out->inplace_calls) return false;
                    memset(b->out->inplace_calls,0,(size_t)b->co->source_words.length);
                }
                b->out->inplace_calls[b->source_ip]=1;
            }
            if(!emit_def(b,RBC_ABC(opcode==OP_CALL?RBC_CALL:RBC_CALL_VARGS,dst,argc,kw),dst,false)) return false;
            break;
        }
        case OP_END_TRY: case OP_HANDLE_EXCEPTION: case OP_RE_RAISE:
            return emit_raw(b,RBC_ABC(opcode==OP_END_TRY?RBC_END_TRY:opcode==OP_HANDLE_EXCEPTION?RBC_HANDLE_EXCEPTION:RBC_RE_RAISE,0,0,0));
        case OP_PUSH_EXCEPTION: case OP_YIELD_RESUME:
            if(!alloc_temp(b,&dst) || !emit_def(b,RBC_ABC(opcode==OP_PUSH_EXCEPTION?RBC_PUSH_EXCEPTION:RBC_YIELD_RESUME,dst,0,0),dst,true)) return false;
            break;
        case OP_YIELD_VALUE:
            b->out->suspendable=true;
            return emit_raw(b,RBC_ABC(RBC_YIELD,op->arg==1?0:r[0],op->arg==1,0));
        case OP_AWAIT: case OP_YIELD_FROM:
            b->out->suspendable=true;
            if(!direct_inplace(d,r[0],1,&dst) || !emit_def(b,RBC_ABC(RBC_AWAIT,dst,0,0),dst,false)) return false;
            break;
        case OP_GET_AWAITABLE: case OP_GET_AITER: case OP_GET_ANEXT: case OP_EXCEPTION_MATCH: case OP_WITH_ENTER: {
            RegOpcode rop=opcode==OP_GET_AWAITABLE?RBC_GET_AWAITABLE:opcode==OP_GET_AITER?RBC_GET_AITER:
                opcode==OP_GET_ANEXT?RBC_GET_ANEXT:opcode==OP_EXCEPTION_MATCH?RBC_EXCEPTION_MATCH:RBC_WITH_ENTER;
            if(!alloc_temp(b,&dst) || !emit_def(b,RBC_ABC(rop,dst,r[0],0),dst,true)) return false;
            break;
        }
        case OP_ASYNC_WITH_ENTER:
            if(!alloc_range(b,3,&dst) || !emit_raw(b,RBC_ABC(RBC_ASYNC_WITH_ENTER,dst,r[0],op->arg&1u))) return false;
            break;
        case OP_ASYNC_WITH_EXIT:
            /* SSA already models the optional preserved return value. Only
             * the exit callable and manager form the in-place ABI window. */
            if(op->operand_count!=((op->arg&2u)?3u:2u) || op->result_count!=1 ||
               !direct_window(d,r,2,&dst) || !emit_def(b,RBC_ABC(RBC_ASYNC_WITH_EXIT,dst,op->arg&1u,0),dst,false)) return false;
            break;
        case OP_WITH_EXIT: return emit_raw(b,RBC_ABC(RBC_WITH_EXIT,r[0],0,0));
        case OP_RETURN_VALUE: return emit_raw(b,op->arg==BC_NOARG?RBC_ABC(RBC_RETURN,r[0],0,0):RBC_ABC(RBC_RETURN_NONE,0,0,0));
        case OP_RAISE: return emit_raw(b,RBC_ABC(RBC_RAISE,r[0],0,0));
        case OP_RAISE_CURRENT: return emit_raw(b,RBC_ABC(RBC_RAISE,0,3,0));
        case OP_RAISE_ASSERT: return emit_raw(b,op->arg?RBC_ABC(RBC_RAISE,r[0],1,0):RBC_ABC(RBC_RAISE,0,2,0));
        case OP_JUMP_FORWARD: case OP_LOOP_BREAK: case OP_LOOP_CONTINUE: case OP_POP_JUMP_IF_FALSE: case OP_POP_JUMP_IF_TRUE:
        case OP_JUMP_IF_TRUE_OR_POP: case OP_JUMP_IF_FALSE_OR_POP: case OP_FOR_ITER:
        case OP_SHORTCUT_IF_FALSE_OR_POP: case OP_POP_JUMP_IF_NOT_MATCH: case OP_BEGIN_TRY: case OP_END_ASYNC_FOR:
        case OP_GUARD_RANGE_LOOP: case OP_GUARD_NUMERIC_LOCAL: case OP_GUARD_RESUME: case OP_GUARD_TUPLE_LOCAL:
        case OP_GUARD_CTOR:
            return direct_terminator(d,k,op,ids,r);
        default: return false;
    }
    if(!op->result_count || dst==HIR_DEAD_REG) return false;
    for(unsigned i=0;i<op->result_count;++i) if(!direct_bind(d,op->result_base+i,(uint16_t)(dst+i))) return false;
    return true;
}
static bool direct_count(HirDirect* d,PyHirValueId id) {
    if(!id || id>d->s->value_count || d->values[id].uses==UINT32_MAX) return false;
    ++d->values[id].uses; return true;
}
/* EA families have a common width, at most one live aggregate and no
 * virtual backedges. Translate their published plan to explicit value IDs. */
static bool direct_virtuals(HirDirect* d,FrontendArena* scratch) {
    if(!d->plan || d->b->virtual_base==d->b->temp_base) return true;
    d->virtuals=FrontendArena__calloc(scratch,(size_t)d->s->value_count+1,1);
    if(!d->virtuals) return false;
    for(int32_t k=0;k<d->s->cfg->block_count;++k) {
        const PyHirBlock* b=&d->s->cfg->blocks[k];
        if(!direct_block_live(d,k)) continue;
        for(int32_t ip=b->start;ip<b->end;++ip)
            if(d->plan[ip].kind==PY_HIR_VIRTUAL_BUILD)
                d->virtuals[d->s->ops[ip].result_base]=d->plan[ip].inputs;
        for(unsigned e=0;e<b->successor_count;++e) {
            if(!direct_edge_live(d,k,e)) continue;
            const PyHirSsaEdge* edge=&d->s->blocks[k].edges[e];
            int32_t target=b->successors[e].block;
            PyHirValueId base=d->s->blocks[target].parameter_base;
            const uint8_t* mask=direct_param_mask(d,target);
            for(unsigned j=0;j<edge->argument_count;++j) {
                unsigned width=d->virtuals[d->s->operands[edge->argument_base+j]];
                if(!width) continue;
                if(target<=k || !mask || mask[j] || (d->virtuals[base+j] && d->virtuals[base+j]!=width)) return false;
                d->virtuals[base+j]=(uint8_t)width;
            }
        }
    }
    return true;
}
/* Translate the existing bounded regional optimizer to SSA projections.
 * The temporary operand vector is used only in this compatibility adapter;
 * neither allocation nor emission reconstructs the operand stack. */
static bool direct_regions(HirDirect* d,FrontendArena* scratch) {
    const PyHirCfg* cfg=d->s->cfg;
    const CodeObject* co=cfg->source;
    /* The regional optimizer has its own small cursor budget. Deep graphs
     * can still use direct SSA emission without regional rewrites. */
    if((uint32_t)cfg->max_stack>PY_HIR_OPT_MAX_STACK) return true;

    /* A region only reduces when a DROP/UNPACK follows another regional
     * instruction (literal, aggregate or stack shuffle) on the same line.
     * Only blocks containing such a pair need their operand stack replayed. */
    bool candidate=false;
    for(int32_t k=0;k<cfg->block_count && !candidate;++k) {
        const PyHirBlock* b=&cfg->blocks[k];
        for(int32_t ip=b->start+1;ip<b->end;++ip) {
            Opcode op=(Opcode)PyHirSource__header(co,ip).opcode;
            PyHirInstruction prev;
            if((op==OP_POP_TOP || op==OP_UNPACK_SEQUENCE) && (!d->plan || d->plan[ip].kind==PY_HIR_KEEP) &&
               hir_instruction(co,PyHirSource__header(co,ip-1),&prev)) { candidate=true; break; }
        }
    }
    if(!candidate) return true;
    c11_vector__ctor(&d->projections,sizeof(HirDirectProjection));
    for(int32_t k=0;k<cfg->block_count;++k) {
        const PyHirBlock* b=&cfg->blocks[k];
        if(!direct_block_live(d,k)) continue;
        bool block_candidate=false;
        for(int32_t ip=b->start+1;ip<b->end && !block_candidate;++ip) {
            Opcode op=(Opcode)PyHirSource__header(co,ip).opcode;
            PyHirInstruction prev;
            block_candidate=(op==OP_POP_TOP || op==OP_UNPACK_SEQUENCE) &&
                hir_instruction(co,PyHirSource__header(co,ip-1),&prev);
        }
        if(!block_candidate) continue;
        PyHirValueId stack[REG_MAX_REGISTERS];
        unsigned depth=(unsigned)b->parameter_count;
        for(unsigned j=0;j<depth;++j) stack[j]=d->s->blocks[k].parameter_base+j;
        for(int32_t ip=b->start;ip<b->end;) {
            PyHirInstruction inst[PY_HIR_MAX_INSTRUCTIONS];
            unsigned count=0; bool reduce=false, abstract=false;
            if(d->virtuals) for(unsigned j=0;j<depth;++j) abstract|=d->virtuals[stack[j]]!=0;
            if(!abstract && ip+1<b->end && hir_instruction(co,PyHirSource__header(co, ip),&inst[0]) &&
               (inst[0].op==PY_HIR_LITERAL || inst[0].op==PY_HIR_TUPLE || inst[0].op==PY_HIR_LIST)) {
                for(int32_t at=ip;at<b->end && count<PY_HIR_MAX_INSTRUCTIONS;++at) {
                    /* Regions bypass direct_op: none may cross a reserved scalar bank. */
                    if((d->plan && d->plan[at].kind!=PY_HIR_KEEP) ||
                       (d->hoist->banks.ops && d->hoist->banks.ops[at]) || PyHirSource__location(co, at).lineno!=PyHirSource__location(co, ip).lineno ||
                       PyHirSource__location(co, at).iblock!=PyHirSource__location(co, ip).iblock || !hir_instruction(co,PyHirSource__header(co, at),&inst[count])) break;
                    reduce|=inst[count].op==PY_HIR_DROP || inst[count].op==PY_HIR_UNPACK;
                    ++count;
                }
            }
            PyHirPlan plan;
            if(count>=2 && reduce && PyHir__plan(inst,count,(uint16_t)depth,&plan) &&
               (plan.eliminated_allocations || plan.eliminated_literals) &&
               cfg->depth[ip+(int32_t)count]==plan.output_count &&
               (plan.output_count || (ip>b->start && PyHirSource__same_location(co,ip-1,ip)))) {
                PyHirValueId inputs[REG_MAX_REGISTERS];
                unsigned input_count=depth;
                memcpy(inputs,stack,depth*sizeof(*stack));
                for(unsigned j=0;j<count;++j)
                    if(!PyHirSsa__advance(d->s,ip+(int32_t)j,stack,&depth)) return false;
                if(depth!=plan.output_count) return false;
                if(!d->regions) {
                    d->regions=FrontendArena__calloc(scratch,(size_t)co->source_words.length,sizeof(*d->regions));
                    if(!d->regions) return false;
                }
                HirDirectRegion* r=&d->regions[ip];
                r->end=ip+(int32_t)count;
                r->base=(uint32_t)d->projections.length;
                for(unsigned j=0;j<depth;++j) {
                    bool duplicate=false;
                    for(unsigned l=0;l<j;++l) if(stack[l]==stack[j]) { duplicate=true; break; }
                    if(duplicate) continue;
                    const PyHirOutput* out=&plan.outputs[j];
                    HirDirectProjection projection={.result=stack[j],.literal_ip=-1,.snapshot=out->snapshot};
                    if(out->kind==PY_HIR_OUTPUT_INPUT) {
                        if(out->index>=input_count) return false;
                        projection.source=inputs[out->index];
                        if(projection.result==projection.source) continue;
                    } else {
                        if(out->index>=count || inst[out->index].op!=PY_HIR_LITERAL) return false;
                        projection.literal_ip=ip+out->index;
                    }
                    FrontendArena__push(HirDirectProjection,scratch,&d->projections,projection);
                    ++r->count;
                }
                ip=r->end;
            } else {
                if(ip+1<b->end && !PyHirSsa__advance(d->s,ip,stack,&depth)) return false;
                ++ip;
            }
        }
    }
    return true;
}
static bool direct_region(HirDirect* d,const HirDirectRegion* r,int32_t ip) {
    RegBuilder* b=d->b;


    const HirDirectProjection* p=r->count?(const HirDirectProjection*)d->projections.data+r->base:NULL;
    uint16_t literal[PY_HIR_MAX_INSTRUCTIONS], snapshots[REG_MAX_REGISTERS];
    for(unsigned i=0;i<PY_HIR_MAX_INSTRUCTIONS;++i) literal[i]=HIR_DEAD_REG;
    for(unsigned i=0;i<REG_MAX_REGISTERS;++i) snapshots[i]=HIR_DEAD_REG;
    direct_reset(d);
    int32_t entry=b->out->code.length;
    /* Preserve source ordering of literal materialization. */
    for(int32_t at=ip;at<r->end;++at) {
        for(unsigned j=0;j<r->count;++j) if(p[j].literal_ip==at) {
            b->source_ip=at;
            if(!alloc_temp(b,&literal[at-ip]) || !emit_def(b,hir_literal_word(PyHirSource__header(b->co, at),literal[at-ip]),literal[at-ip],false)) return false;
            break;
        }
    }
    b->source_ip=r->end-1;
    for(unsigned j=0;j<r->count;++j) {
        uint16_t reg;
        if(p[j].literal_ip>=0) reg=literal[p[j].literal_ip-ip];
        else {
            if(!direct_read(d,p[j].source,&reg)) return false;
            if(p[j].snapshot && reg<b->alloc_base) {
                uint16_t* snap=&snapshots[reg];
                if(*snap==HIR_DEAD_REG && (!alloc_temp(b,snap) || !emit_move(b,*snap,reg))) return false;
                reg=*snap;
            }
            if(!direct_consume(d,p[j].source)) return false;
        }
        if(!direct_bind(d,p[j].result,reg)) return false;
    }
    if(entry==b->out->code.length) {
        if(!entry || b->analysis.leader[ip]) return false;
        int32_t anchor=c11__getitem(int32_t,&b->out->source_ip,entry-1);
        if(anchor<0 || anchor>=ip || ip-anchor>(int32_t)PY_HIR_MAX_INSTRUCTIONS ||
           PyHirSource__location(b->co, anchor).lineno!=PyHirSource__location(b->co, ip).lineno || PyHirSource__location(b->co, anchor).iblock!=PyHirSource__location(b->co, ip).iblock) return false;
        for(int32_t at=anchor+1;at<=ip;++at) if(b->analysis.leader[at]) return false;
    }
    for(int32_t at=ip;at<r->end;++at) b->source_to_reg[at]=entry;
    b->last_def_retargetable=false;
    return true;
}
static bool direct_emit(RegBuilder* b,const PyHirSsa* s,FrontendArena* scratch,
                        const PyHirRewrite* plan,const uint8_t* live_blocks,const uint8_t* live_params,const PyHirHoist* hoist, bool regions) {
    HirDirect d={.b=b,.s=s,.plan=plan,.live_blocks=live_blocks,.live_params=live_params,.hoist=hoist};
    d.values=FrontendArena__calloc(scratch,(size_t)s->value_count+1,sizeof(*d.values));
    if(!d.values || !direct_virtuals(&d,scratch) ||
       (regions && !direct_regions(&d,scratch))) return false;
    for(PyHirValueId i=0;i<=s->value_count;++i) d.values[i].location=DIRECT_UNBOUND;
    for(int32_t k=0;k<s->cfg->block_count;++k) {
        const PyHirBlock* block=&s->cfg->blocks[k]; const PyHirSsaBlock* sb=&s->blocks[k];
        if(!direct_block_live(&d,k) || block->start==block->end) continue;
        for(int32_t ip=block->start;ip<block->end;++ip) {
            if(d.regions && d.regions[ip].end) {
                const HirDirectRegion* r=&d.regions[ip];
                const HirDirectProjection* p=r->count?(const HirDirectProjection*)d.projections.data+r->base:NULL;
                for(unsigned j=0;j<r->count;++j) if(p[j].source && !direct_count(&d,p[j].source)) return false;
                ip=r->end-1; continue;
            }
            if(s->control) {
                const PyHirControlOp* state=&s->control->ops[ip];
                if(state->resume_ip>=0) for(int32_t j=0;j<state->resume_depth;++j)
                    if(!direct_count(&d,s->control->resume_operands[state->resume_operand_base+(unsigned)j])) return false;
            }
            if(plan && plan[ip].kind==PY_HIR_REUSE_VALUE && !direct_count(&d,plan[ip].value)) return false;
            /* A scalar store reads only its value (the container and key are
             * skipped), a scalar start only the components it copies. */
            if(plan && plan[ip].kind==PY_HIR_SCALAR_STORE &&
               (!s->ops[ip].operand_count || !direct_count(&d,s->operands[s->ops[ip].operand_base]))) return false;
            if(plan && plan[ip].kind==PY_HIR_SCALAR_INNER)
                for(unsigned j=0;j<s->ops[ip].operand_count && j<12;++j)
                    if(((plan[ip].value>>(4u+j))&1u) && !direct_count(&d,s->operands[s->ops[ip].operand_base+j])) return false;
            if(plan && plan[ip].kind==PY_HIR_SCALAR_START)
                for(unsigned j=0;j<s->ops[ip].operand_count && j<16;++j)
                    if(((plan[ip].value>>j)&1u) && !direct_count(&d,s->operands[s->ops[ip].operand_base+j])) return false;
            if(!direct_real_inputs(&d,ip) || direct_covered_guard(s,ip)) continue;
            const PyHirSsaOp* op=&s->ops[ip];
            for(unsigned j=0;j<op->operand_count;++j)
                if(!direct_count(&d,s->operands[op->operand_base+j])) return false;
        }
        for(unsigned e=0;e<block->successor_count;++e) {
            if(!direct_edge_live(&d,k,e) || block->successors[e].kind==PY_HIR_EDGE_HANDLER_ENTRY) continue;
            const PyHirSsaEdge* edge=&sb->edges[e];
            const uint8_t* mask=direct_param_mask(&d,block->successors[e].block);
            bool dynamic=block->successor_count>1 && (!plan || plan[block->end-1].kind!=PY_HIR_FOLD_BRANCH);
            for(unsigned j=0;j<edge->argument_count;++j) {
                /* Dynamic terminators retain their full canonical ABI for now. */
                if(mask && !mask[j]) { if(dynamic) return false; continue; }
                if(!direct_count(&d,s->operands[edge->argument_base+j])) return false;
            }
        }
    }
    for(int32_t k=0;k<s->cfg->block_count;++k) {
        const PyHirBlock* block=&s->cfg->blocks[k]; const PyHirSsaBlock* sb=&s->blocks[k];
        if(!direct_block_live(&d,k) || block->start==block->end) continue;
        /* Only registers below the current high-water mark were ever bound. */
        memset(d.refs,0,(size_t)b->max_reg_plus_one*sizeof(d.refs[0])); b->last_def_retargetable=false;
        memset(d.live,0,sizeof(d.live));
        d.virtual_live=d.local_virtual_live=0;
        if(d.virtuals) for(int32_t i=0;i<block->parameter_count;++i) {
            unsigned width=d.virtuals[sb->parameter_base+(unsigned)i];
            if(width) { if(d.virtual_live) return false; d.virtual_live=(uint8_t)width; }
        }
        const uint8_t* mask=direct_param_mask(&d,k);
        for(int32_t i=0;i<block->parameter_count;++i) {
            if(mask && !mask[i]) continue;
            if(!direct_bind(&d,sb->parameter_base+(unsigned)i,(uint16_t)(b->stack_base+i))) return false;
        }
        if(k==0 && !direct_prologue(&d)) return false;
        for(int32_t ip=block->start;ip<block->end;++ip) {
            b->source_ip=ip; b->source_to_reg[ip]=b->out->code.length;
            if(d.regions && d.regions[ip].end) {
                if(!direct_region(&d,&d.regions[ip],ip)) return false;
                ip=d.regions[ip].end-1;
            } else if(!direct_op(&d,k,&s->ops[ip])) return false;
            /* A store ended a binding that may have been virtual: it is real now. */
            if(hoist->banks.ops && (hoist->banks.ops[ip]&PY_HIR_BANK_KILL)) {
                const uint16_t flag=direct_bank_flag(&d,hoist->banks.ops[ip]&PY_HIR_BANK_INDEX);
                if(!flag || !direct_set_bool(&d,flag,true)) return false;
                b->last_def_retargetable=false;
            }
        }
        if(block->successor_count==1 && block->successors[0].kind==PY_HIR_EDGE_FALLTHROUGH) {
            direct_reset(&d);
            if(!direct_copy_edge(&d,k,0)) return false;
        }
        /* Uses of this block's definitions cannot leak into subsequent
         * blocks. A successor binds fresh SSA parameter IDs. */
        for(int32_t j=0;j<block->parameter_count;++j) d.values[sb->parameter_base+(unsigned)j].uses=0;
        for(int32_t ip=block->start;ip<block->end;++ip)
            for(unsigned j=0;j<s->ops[ip].result_count;++j) d.values[s->ops[ip].result_base+j].uses=0;
    }
    if(d.guarded_local) b->out->no_jit=true;
    return true;
}
/* Transactional direct emission. A regional rewrite that cannot preserve
 * its source anchor is optional: retry the same verified graph without it.
 * Do not rebuild the SSA graph or retain failed emission scratch. */
static bool try_direct_lower(RegBuilder* b,const PyHirRewrite* plan,const uint8_t* live_blocks,const uint8_t* live_params,const PyHirSsa* graph,const PyHirHoist* hoist, bool regions, bool eligible) {
    if(!eligible) {
#if TINYPY_HIR_DIRECT_DIAGNOSTICS
        fprintf(stderr,"[TinyPy HIR fallback] %s: eligibility or budget (%d operations)\n",b->co->name?b->co->name->data:"?",b->co->source_words.length);
#endif
        return false;
    }
    FrontendArena graph_scratch={0}; PyHirSsa s;
    if(!graph->cfg) {
        if(!PyHirSsa__build_structural(&s,&graph_scratch,&b->analysis)) {
            FrontendArena__destroy(&graph_scratch);
#if TINYPY_HIR_DIRECT_DIAGNOSTICS
            fprintf(stderr,"[TinyPy HIR fallback] %s: structural SSA rejected (%d operations)\n",b->co->name?b->co->name->data:"?",b->co->source_words.length);
#endif
            return false;
        }
        graph=&s;
    }
    for(unsigned attempt=0;attempt<(regions?2u:1u);++attempt) {
        FrontendArena scratch={0}; RegBuilder trial=*b;
        bool ok=direct_emit(&trial,graph,&scratch,plan,live_blocks,live_params,hoist,regions && !attempt);
        FrontendArena__destroy(&scratch);
        if(ok) {
            *b=trial;
            FrontendArena__destroy(&graph_scratch);
            return true;
        }
#if TINYPY_HIR_DIRECT_DIAGNOSTICS
        fprintf(stderr,"[TinyPy HIR %s] %s: emission at source %d (%d operations)\n",
                regions && !attempt?"retry":"fallback",b->co->name?b->co->name->data:"?",trial.source_ip,b->co->source_words.length);
#endif
        c11_vector__clear(&b->out->code); c11_vector__clear(&b->out->source_ip);
        if(b->out->inplace_calls) py_free(b->out->inplace_calls);
        b->out->inplace_calls=NULL; b->out->max_call_window=0; b->out->suspendable=false;
        for(int32_t i=0;i<=b->co->source_words.length;++i) b->source_to_reg[i]=-1;
        set_error(b->error,REG_LOWER_OK,-1,"%s","");
    }
    FrontendArena__destroy(&graph_scratch);
    return false;
}
