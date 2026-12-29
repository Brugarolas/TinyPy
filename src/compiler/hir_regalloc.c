#include "tinypy/compiler/hir_regalloc.h"
#include "tinypy/compiler/arena.h"
#include "tinypy/compiler/hir.h"

#if TINYPY_ENABLE_HIR && TINYPY_HIR_REGALLOC && !TINYPY_ENABLE_WATCHDOG

/* Bound all compilation work. These are optimization budgets, not VM limits. */
#define RA_MAX_WORDS 4096
#define RA_MAX_BLOCKS 512
#define RA_MAX_INTERVALS 4096
#define RA_MAX_WORK 2000000u
#define RA_REGS 256u

typedef struct Bits { uint64_t w[4]; } Bits;
static void add(Bits* s, unsigned r) { s->w[r >> 6] |= UINT64_C(1) << (r & 63); }
static bool has(Bits s, unsigned r) { return (s.w[r >> 6] >> (r & 63)) & 1u; }
static Bits join(Bits a, Bits b) { for(unsigned i=0;i<4;i++) a.w[i] |= b.w[i]; return a; }
static Bits minus(Bits a, Bits b) { for(unsigned i=0;i<4;i++) a.w[i] &= ~b.w[i]; return a; }
static bool equal(Bits a, Bits b) { return memcmp(&a,&b,sizeof(a)) == 0; }
static unsigned high_reg(Bits s, unsigned floor, unsigned limit) {
    for(unsigned r=limit;r>floor;) if(has(s,--r)) return r+1;
    return floor;
}

typedef struct Access {
    Bits read, write, window;
    uint8_t fields; /* Which explicit A/B/C bytes are register operands; bit 3: three-address object in C. */
} Access;

static bool range(Bits* s, unsigned r, unsigned n, unsigned limit) {
    if(!n) return true;
    if(r > limit || n > limit-r) return false;
    for(unsigned i=0;i<n;i++) add(s,r+i);
    return true;
}

/* The decoder is intentionally restricted to pre-quickening instructions.
 * Conditional writes are modeled as reads of the old value too, so no
 * incoming value can disappear on an edge where the write is not executed.
 * Consecutive operands carry a window constraint, preserving their offsets
 * even when a whole group can be relocated. */
static bool access(RegBytecode w, unsigned limit, Access* e) {
    *e=(Access){0};
    unsigned a=RBC_A(w), b=RBC_B(w), c=RBC_C(w);
    RegOpcode op=RBC_OP(w);
#define READ(r) do { if((r)>=limit) return false; add(&e->read,(r)); } while(0)
#define WRITE(r) do { if((r)>=limit) return false; add(&e->write,(r)); } while(0)
#define RR(r,n) do { if(!range(&e->read,(r),(n),limit)||!range(&e->window,(r),(n),limit)) return false; } while(0)
#define WW(r,n) do { if(!range(&e->write,(r),(n),limit)||!range(&e->window,(r),(n),limit)) return false; } while(0)
#define F(a) e->fields=(a)
    switch(op) {
    case RBC_NOP: case RBC_SUPER_DATA: case RBC_JUMP: case RBC_RETURN_NONE:
    case RBC_DELETE_GLOBAL: case RBC_DELETE_NAME: break;
    case RBC_MOVE: case RBC_NEG: case RBC_NOT: case RBC_INVERT: case RBC_POS: case RBC_GET_ITER:
    case RBC_UNARY_STAR: case RBC_WITH_ENTER:
        READ(b); WRITE(a); F(3); break;
    case RBC_LOAD_CONST: case RBC_LOAD_NONE: case RBC_LOAD_NIL: case RBC_LOAD_ELLIPSIS:
    case RBC_LOAD_I16: case RBC_LOAD_NAME_INT: case RBC_LOAD_GLOBAL: case RBC_LOAD_NONLOCAL:
    case RBC_LOAD_FUNCTION: case RBC_BUILD_BYTES: case RBC_LOAD_NAME: case RBC_LOAD_CLASS_GLOBAL:
    case RBC_IMPORT_PATH:
        WRITE(a); F(1); break;
    case RBC_LOAD_BOOL:
        WRITE(a); F(1); if(c) READ(c-1u); break; /* C is a fixed local + 1. */
    case RBC_CHECK_BOUND: case RBC_STORE_GLOBAL: case RBC_DELETE_ATTR: case RBC_RETURN:
    case RBC_STORE_NAME: case RBC_PRINT_EXPR: case RBC_IMPORT_STAR: case RBC_END_CLASS:
    case RBC_STORE_CLASS_ATTR: case RBC_ADD_CLASS_ANNOTATION: case RBC_WITH_EXIT:
        READ(a); F(1); break;
    case RBC_LOAD_ATTR:
        /* Three-address form: the object is register C & 0x7F (see regbytecode.h). */
        if(RBC_ATTR_IS3(w)) { READ(RBC_ATTR_OBJECT(w,0)); WRITE(a); F(1|8); break; }
        READ(a); WRITE(a); F(1); break;
    case RBC_MAKE_CELL: READ(a); WRITE(a); F(1); break;
    case RBC_LOAD_DEREF: READ(RBC_BX(w)); WRITE(a); F(1); break;
    case RBC_STORE_DEREF: READ(a); READ(RBC_BX(w)); F(1); break;
    case RBC_DELETE_DEREF: READ(a); F(1); break;
    case RBC_STORE_CLOSURE: READ(a); F(1); break;
    case RBC_DELETE_FAST: case RBC_FORMAT_STRING: case RBC_BUILD_IMAG:
    case RBC_BEGIN_CLASS:
        READ(a); WRITE(a); F(1); break;
    case RBC_LOAD_METHOD:
        if(RBC_ATTR_IS3(w)) { READ(RBC_ATTR_OBJECT(w,0)); WW(a,2); F(1|8); break; }
        READ(a); WW(a,2); F(1); break;
    case RBC_STORE_ATTR:
        if(RBC_ATTR_IS3(w)) { READ(a); READ(RBC_ATTR_OBJECT(w,0)); F(1|8); break; }
        RR(a,2); F(1); break;
    case RBC_BUILD_TUPLE: case RBC_BUILD_LIST: case RBC_BUILD_STRING: case RBC_BUILD_SET:
    case RBC_BUILD_DICT:
        RR(b,op==RBC_BUILD_DICT?2u*c:c); WRITE(a); F(c?3:1); break;
    case RBC_BUILD_SLICE: RR(a,3); WRITE(a); F(1); break;
    case RBC_LOAD_SUBSCR: case RBC_MATCH_PATTERN:
    case RBC_ADD: case RBC_SUB: case RBC_MUL: case RBC_TRUEDIV: case RBC_FLOORDIV:
    case RBC_MOD: case RBC_POW: case RBC_LSHIFT: case RBC_RSHIFT: case RBC_BITAND:
    case RBC_BITOR: case RBC_BITXOR: case RBC_MATMUL:
    case RBC_CMP_LT: case RBC_CMP_LE: case RBC_CMP_EQ: case RBC_CMP_NE: case RBC_CMP_GT:
    case RBC_CMP_GE: case RBC_IS: case RBC_IS_NOT: case RBC_CONTAINS: case RBC_NOT_CONTAINS:
        READ(b); READ(c); WRITE(a); F(7); break;
    case RBC_STORE_SUBSCR: case RBC_DICT_ADD:
        READ(a); READ(b); READ(c); F(7); break;
    case RBC_DELETE_SUBSCR: case RBC_LIST_APPEND: case RBC_SET_ADD:
        READ(a); READ(b); F(3); break;
    case RBC_ADD_I8: case RBC_SUB_I8: case RBC_MUL_I8:
    case RBC_CMP_LT_I8: case RBC_CMP_LE_I8: case RBC_CMP_EQ_I8: case RBC_CMP_NE_I8:
    case RBC_CMP_GT_I8: case RBC_CMP_GE_I8:
        READ(b); WRITE(a); F(3); break;
    case RBC_FOR_ITER: case RBC_SHORTCUT_IF_FALSE_OR_POP: case RBC_JUMP_IF_NOT_MATCH:
        RR(a,2); F(1); break;
    case RBC_JUMP_IF_FALSE: case RBC_JUMP_IF_TRUE: case RBC_JUMP_IF_TRUE_OR_POP:
    case RBC_JUMP_IF_FALSE_OR_POP: case RBC_CMP_I8_BRANCH:
        READ(a); F(1); break;
    case RBC_CMP_BRANCH: READ(a); READ(b); F(3); break;
    case RBC_CALL: case RBC_CALL_VARGS:
        RR(a,2u+b+2u*c); WRITE(a); F(1); break;
    case RBC_UNPACK_SEQUENCE:
        READ(b); WW(a,c); F(c?3:2); break;
    case RBC_UNPACK_EX:
        READ(a); WW(a,1u+b+c); F(1); break;
    case RBC_RAISE: if(b<2) { READ(a); F(1); } break;
    default: return false;
    }
#undef READ
#undef WRITE
#undef RR
#undef WW
#undef F
    return true;
}

/* Return the real successors, skipping the fused compare payload. */
static int successors(const RegBytecode* words, int n, int pc, int out[2], bool* term) {
    RegBytecode w=words[pc]; *term=true;
    switch(RBC_OP(w)) {
    case RBC_RETURN: case RBC_RETURN_NONE: case RBC_RAISE: return 0;
    case RBC_JUMP: out[0]=pc+RBC_SBX(w); return 1;
    case RBC_FOR_ITER: case RBC_JUMP_IF_FALSE: case RBC_JUMP_IF_TRUE:
    case RBC_JUMP_IF_TRUE_OR_POP: case RBC_JUMP_IF_FALSE_OR_POP:
    case RBC_SHORTCUT_IF_FALSE_OR_POP: case RBC_JUMP_IF_NOT_MATCH:
        out[0]=pc+1; out[1]=pc+RBC_SBX(w); return 2;
    case RBC_CMP_BRANCH: case RBC_CMP_I8_BRANCH:
        if(pc+1>=n || RBC_OP(words[pc+1])!=RBC_SUPER_DATA) return -1;
        out[0]=pc+1+RBC_SBX(words[pc+1]); out[1]=pc+2+RBC_A(words[pc+1]); return 2;
    default: *term=false; out[0]=pc+1; return 1;
    }
}

typedef struct Block {
    int start,end;
    int succ[2];
    unsigned count, definitions;
    Bits use,def,in,out;
} Block;

typedef struct Interval {
    uint16_t start,end; /* Inclusive half-instruction positions. */
    uint16_t parent;
    int16_t min_shift; /* Lower bound on this group's displacement. */
    uint8_t old, color;
    bool fixed;
} Interval;

typedef struct OperandIds { uint16_t id[4]; } OperandIds; /* A, B, C, three-address object */

static uint16_t new_interval(Interval* intervals,unsigned* count,unsigned capacity,unsigned reg,unsigned pos,bool fixed) {
    if(*count >= capacity) return 0;
    unsigned i=++*count;
    intervals[i]=(Interval){.start=(uint16_t)pos,.end=(uint16_t)pos,.parent=(uint16_t)i,
                            .min_shift=-255,.old=(uint8_t)reg,.color=(uint8_t)reg,.fixed=fixed};
    return (uint16_t)i;
}

static bool overlaps(Interval a,Interval b) { return a.start<=b.end && b.start<=a.end; }

static uint16_t group_root(Interval* intervals,uint16_t i) {
    uint16_t root=i;
    while(intervals[root].parent!=root) root=intervals[root].parent;
    while(i!=root) { uint16_t next=intervals[i].parent; intervals[i].parent=root; i=next; }
    return root;
}

/* The original registers already satisfy every offset constraint. All
 * members of a group therefore need the same displacement, rather than a
 * separately stored weighted union-find edge. Keep the earliest root. */
static void unite(Interval* intervals,uint16_t a,uint16_t b) {
    a=group_root(intervals,a); b=group_root(intervals,b);
    if(a==b) return;
    if(a>b) { uint16_t t=a; a=b; b=t; }
    intervals[b].parent=a;
    intervals[a].fixed=intervals[a].fixed||intervals[b].fixed;
}

typedef struct Displacements { uint64_t w[8]; } Displacements;
static void forbid(Displacements* d,int displacement) {
    unsigned i=(unsigned)(displacement+255);
    d->w[i>>6] |= UINT64_C(1)<<(i&63);
}
static bool forbidden(Displacements d,int displacement) {
    unsigned i=(unsigned)(displacement+255);
    return (d.w[i>>6]>>(i&63))&1u;
}

/* Split at every unconditional definition and basic-block boundary. Live-in
 * and live-out values stay in their original slots. Each constrained window
 * joins only the intervals that reach it, not every use of that register in
 * the function. At lendable calls, pin live-through values and constrain
 * the window to stay above them: the callee can borrow the dead suffix. */
static bool may_lend(const RegCode* code,const CodeObject* co,int pc) {
    if(RBC_OP(((const RegBytecode*)code->code.data)[pc])!=RBC_CALL || !code->inplace_calls) return false;
    if(!co || !code->source_ip.data || pc>=code->source_ip.length) return true;
    int ip=((const int32_t*)code->source_ip.data)[pc];
    return ip<0 || ip>=co->source_words.length || code->inplace_calls[ip]!=0;
}

static bool allocate_block(const RegCode* code,const CodeObject* co,
                           const RegBytecode* words, RegBytecode* result, const Block* block,
                           unsigned base,unsigned limit,Interval* intervals,unsigned capacity,
                           OperandIds* ids,unsigned* budget) {
    uint16_t current[RA_REGS]={0};
    unsigned count=0;
    unsigned start=(unsigned)block->start*2, end=(unsigned)block->end*2;
    for(unsigned r=base;r<limit;r++) if(has(block->in,r)) {
        current[r]=new_interval(intervals,&count,capacity,r,start,true);
        if(!current[r]) return false;
    }
    for(int pc=block->start;pc<block->end;pc++) {
        RegBytecode w=words[pc]; Access e;
        if(!access(w,limit,&e)) return false;
        unsigned pos=(unsigned)pc*2;
        /* A dying input of a copy-like definition may share its result's
         * color: MOVE, and the three-address attribute loads, which read
         * their object before writing A. */
        bool split_move=(RBC_OP(w)==RBC_MOVE && RBC_A(w)!=RBC_B(w)) ||
            ((RBC_OP(w)==RBC_LOAD_ATTR || RBC_OP(w)==RBC_LOAD_METHOD) && RBC_ATTR_IS3(w) &&
             RBC_A(w)!=RBC_ATTR_OBJECT(w,0));
        for(unsigned r=base;r<limit;r++) {
            bool rd=has(e.read,r),wr=has(e.write,r);
            if(!rd&&!wr) continue;
            if(rd) {
                if(!current[r]) return false; /* Must be a live-in or earlier definition. */
                intervals[current[r]].end=(uint16_t)pos;
            }
            if(wr&&!rd) {
                current[r]=new_interval(intervals,&count,capacity,r,pos+(unsigned)split_move,false);
                if(!current[r]) return false;
            }
        }
        uint16_t group=0;
        bool anchor=false;
        for(unsigned r=0;r<limit;r++) if(has(e.window,r)) {
            if(r<base) { anchor=true; continue; }
            if(!current[r]) return false;
            if(group) unite(intervals,group,current[r]);
            else group=current[r];
        }
        if(anchor && group) intervals[group_root(intervals,group)].fixed=true;
        unsigned reg[4]={RBC_A(w),RBC_B(w),RBC_C(w),RBC_ATTR_OBJECT(w,0)};
        OperandIds* op=&ids[pc-block->start];
        *op=(OperandIds){0};
        for(unsigned k=0;k<4;k++) if((e.fields&(1u<<k)) && reg[k]>=base) {
            if(!current[reg[k]]) return false;
            op->id[k]=current[reg[k]];
        }
    }
    for(unsigned r=base;r<limit;r++) if(has(block->out,r)) {
        if(!current[r]) return false;
        intervals[current[r]].end=(uint16_t)end;
        intervals[current[r]].fixed=true;
    }
    for(int pc=block->start;pc<block->end;pc++) if(may_lend(code,co,pc)) {
        unsigned pos=(unsigned)pc*2;
        unsigned a=RBC_A(words[pc]);
        uint16_t window=ids[pc-block->start].id[0];
        if(!window || a<code->temp_base) return false;
        if(*budget<count) return false;
        *budget-=count;
        /* Only the result (A) survives inside a lendable call window. The
         * old emitter promises every other live operand is below A. Pin
         * those live-through intervals and preserve that promise even when
         * relocating the call window. Canonical slots remain below it. */
        unsigned min_base=code->temp_base;
        for(unsigned i=1;i<=count;i++) {
            Interval* v=&intervals[i];
            if(v->start>pos || v->end<=pos || i==window) continue;
            if(v->old>=a) return false;
            v->fixed=true;
            if((unsigned)v->old+1u>min_base) min_base=(unsigned)v->old+1u;
        }
        Interval* root=&intervals[group_root(intervals,window)];
        int shift=(int)min_base-(int)a;
        if(shift>root->min_shift) root->min_shift=(int16_t)shift;
    }
    /* Propagate boundary/call pins after all windows have been joined. */
    for(unsigned i=1;i<=count;i++) {
        uint16_t root=group_root(intervals,(uint16_t)i);
        if(intervals[i].fixed) intervals[root].fixed=true;
    }
    /* Intervals are in start order; a group's root is its first interval.
     * Choose the lowest displacement compatible with every member and all
     * earlier or fixed groups. This preserves holes inside windows without
     * holding unrelated registers for the entire lifetime of the group. */
    for(unsigned i=1;i<=count;i++) {
        Interval* root=&intervals[i];
        if(root->parent!=i || root->fixed) continue;
        if(*budget<count) return false;
        *budget-=count;
        int low=root->min_shift,high=255;
        Displacements blocked={0};
        for(unsigned m=i;m<=count;m++) if(intervals[m].parent==i) {
            Interval* v=&intervals[m];
            int lower=(int)base-v->old,upper=(int)limit-1-v->old;
            if(lower>low) low=lower;
            if(upper<high) high=upper;
            if(*budget<count) return false;
            *budget-=count;
            for(unsigned j=1;j<=count;j++) {
                Interval* other=&intervals[j];
                unsigned g=other->parent;
                if(g==i || (g>i&&!intervals[g].fixed) || !overlaps(*v,*other)) continue;
                forbid(&blocked,(int)other->color-v->old);
            }
        }
        int delta=low;
        while(delta<=high && forbidden(blocked,delta)) ++delta;
        if(delta>high) return false;
        if(*budget<count) return false;
        *budget-=count;
        for(unsigned m=i;m<=count;m++) if(intervals[m].parent==i)
            intervals[m].color=(uint8_t)((int)intervals[m].old+delta);
    }
    /* Verify every overlapping pair, including pinned intervals. No partial
     * edit is published if the constraints cannot be satisfied. */
    for(unsigned i=1;i<=count;i++) {
        if(*budget<i) return false;
        *budget-=i;
        for(unsigned j=1;j<i;j++) if(intervals[i].color==intervals[j].color && overlaps(intervals[i],intervals[j])) return false;
    }
    /* Independently check the frame-lending invariant against the final
     * colors before committing a block. Dead call operands can be clobbered;
     * every live-through value must still be below the new call base. */
    for(int pc=block->start;pc<block->end;pc++) if(may_lend(code,co,pc)) {
        unsigned pos=(unsigned)pc*2;
        uint16_t window=ids[pc-block->start].id[0];
        unsigned a=intervals[window].color;
        if(a<code->temp_base || *budget<count) return false;
        *budget-=count;
        for(unsigned i=1;i<=count;i++) if(i!=window && intervals[i].start<=pos && intervals[i].end>pos && intervals[i].color>=a)
            return false;
    }
    /* A three-address object register has seven bits. Check before writing
     * any word of the block, so a failure leaves it untouched. */
    for(int pc=block->start;pc<block->end;pc++) {
        uint16_t id=ids[pc-block->start].id[3];
        if(id && intervals[id].color>RBC_ATTR3_MAX_OBJECT) return false;
    }
    for(int pc=block->start;pc<block->end;pc++) {
        RegBytecode w=words[pc]; OperandIds op=ids[pc-block->start];
        for(unsigned k=0;k<3;k++) if(op.id[k]) {
            unsigned shift=8u*(k+1u);
            w=(w&~(UINT32_C(255)<<shift))|((uint32_t)intervals[op.id[k]].color<<shift);
        }
        if(op.id[3])
            w=(w&~(UINT32_C(255)<<24))|((uint32_t)(RBC_ATTR3_FLAG|intervals[op.id[3]].color)<<24);
        result[pc]=w;
    }
    return true;
}

static void publish(RegCode* code, const RegBytecode* words, unsigned high) {
    RegBytecode* dst=code->code.data;
    if(dst!=words) memcpy(dst,words,(size_t)code->code.length*sizeof(*dst));
    /* Zero-width windows have no live operands, but helper calls still form
     * a pointer from their encoded base. Keep that pointer inside the bank. */
    for(int pc=0;pc<code->code.length;pc++) if(!RBC_C(dst[pc])) {
        switch(RBC_OP(dst[pc])) {
        case RBC_BUILD_TUPLE: case RBC_BUILD_LIST: case RBC_BUILD_STRING:
        case RBC_BUILD_SET: case RBC_BUILD_DICT: dst[pc]&=~UINT32_C(0x00ff0000); break;
        case RBC_UNPACK_SEQUENCE: dst[pc]&=~UINT32_C(0x0000ff00); break;
        default: break;
        }
    }
    code->nregs=(uint16_t)high;
    if(code->temp_base>high) code->temp_base=(uint16_t)high;
}

bool PyHirRegAlloc__compact(RegCode* code, const CodeObject* co) {
    if(!code || code->has_handlers || code->suspendable || code->code.length<1 ||
       code->code.length>RA_MAX_WORDS || code->temp_base>code->nregs || code->nregs>RA_REGS) return false;
    const int n=code->code.length;
    const unsigned limit=code->nregs;
    unsigned base=code->temp_base;
#if TINYPY_HIR_REUSE_CANONICAL
    if(co && co->nlocals>=0 && (unsigned)co->nlocals<=base) base=(unsigned)co->nlocals;
#endif
    /* RegVM__force_frame reads the frame state and bank registers by number:
     * keep them (and everything below) where the emitter put them. */
    if(code->frame_state) {
        const RegFrameState* state=code->frame_state;
        unsigned high=state->inspected+1u;
        for(unsigned j=0;j<state->count;++j) {
            if(state->banks[j].flag+1u>high) high=state->banks[j].flag+1u;
            if((unsigned)state->banks[j].bank+state->banks[j].width>high) high=(unsigned)state->banks[j].bank+state->banks[j].width;
        }
        if(high>base) base=high;
    }
    const RegBytecode* words=code->code.data;
    if(!words) return false;
    /* BEGIN_CLASS publishes an address into the frame (VM::curr_class).
     * Its lifetime is not captured by explicit register reads, especially
     * while decorators run. Keep every such slot fixed for the whole body. */
    for(int pc=0;pc<n;++pc) if(RBC_OP(words[pc])==RBC_BEGIN_CLASS) {
        unsigned slot=RBC_A(words[pc]);
        if(slot>=limit) return false;
        if(slot>=base) base=slot+1u;
    }
    if(base>=limit) return false;
    /* The original emitter's high-water mark can include registers removed
     * by peepholes. In addition, a fixed ABI window at the highest used
     * index proves that recoloring cannot reduce the frame further. Avoid
     * allocating any analysis storage for these common cases. */
    Bits used={0}, fixed={0};
    for(int pc=0;pc<n;pc++) {
        Access e; if(!access(words[pc],limit,&e)) return false;
        used=join(used,join(e.read,e.write));
        /* Windows touching a fixed slot cannot move. Other windows,
         * including lendable calls, may relocate subject to constraints. */
        bool anchored=false;
        for(unsigned r=0;!anchored&&r<base;r++) anchored=has(e.window,r);
        if(anchored) fixed=join(fixed,e.window);
    }
    unsigned used_high=high_reg(used,base,limit);
    unsigned fixed_high=high_reg(fixed,base,limit);
    if(used_high==fixed_high || used_high-base<2) {
        if(used_high>=limit) return false;
        publish(code,words,used_high);
        return true;
    }
    FrontendArena arena={0}; arena.minimum_capacity=2048;
    bool changed=false;
    uint8_t* leaders=FrontendArena__calloc(&arena,(size_t)n+1,1);
    int* block_of=FrontendArena__alloc(&arena,(size_t)n*sizeof(int));
    if(!leaders||!block_of) goto done;
    leaders[0]=leaders[n]=1;
    for(int pc=0;pc<n;pc++) {
        Access e; if(!access(words[pc],limit,&e)) goto done;
        if(RBC_OP(words[pc])==RBC_SUPER_DATA) continue;
        int succ[2]; bool term;
        int k=successors(words,n,pc,succ,&term);
        if(k<0) goto done;
        if(!term) continue;
        for(int i=0;i<k;i++) {
            if(succ[i]<0||succ[i]>=n||RBC_OP(words[succ[i]])==RBC_SUPER_DATA) goto done;
            leaders[succ[i]]=1;
        }
        int next=pc+1;
        if(RBC_OP(words[pc])==RBC_CMP_BRANCH||RBC_OP(words[pc])==RBC_CMP_I8_BRANCH) next++;
        leaders[next]=1;
    }
    unsigned nb=0;
    for(int i=0;i<n;i++) nb+=leaders[i]!=0;
    if(nb>RA_MAX_BLOCKS) goto done;
    Block* blocks=FrontendArena__calloc(&arena,nb,sizeof(Block));
    if(!blocks) goto done;
    unsigned bi=0;
    for(int pc=0;pc<n;) {
        Block* b=&blocks[bi]; b->start=pc;
        do {
            Access e; if(!access(words[pc],limit,&e)) goto done;
            b->use=join(b->use,minus(e.read,b->def)); b->def=join(b->def,e.write);
            for(unsigned r=base;r<used_high;r++) if(has(e.write,r)&&!has(e.read,r)) ++b->definitions;
            block_of[pc++]=(int)bi;
        } while(pc<n&&!leaders[pc]);
        b->end=pc; bi++;
    }
    for(unsigned i=0;i<nb;i++) {
        Block* b=&blocks[i]; int last=b->end-1;
        if(RBC_OP(words[last])==RBC_SUPER_DATA) --last;
        if(last<b->start) goto done;
        bool term; int k=successors(words,n,last,b->succ,&term);
        if(k<0) goto done;
        b->count=(unsigned)k;
        for(int j=0;j<k;j++) {
            int t=b->succ[j]; if(t<0||t>=n||!leaders[t]) goto done;
            b->succ[j]=block_of[t];
        }
    }
    /* Monotone backward may-liveness. A budgeted reverse sweep is fast for
     * straight-line code and loops; a cutoff never publishes partial facts. */
    bool dirty=true;
    for(unsigned round=0;dirty;round++) {
        if(round>128) goto done;
        dirty=false;
        for(unsigned i=nb;i-->0;) {
            Block* b=&blocks[i]; Bits out={0};
            for(unsigned j=0;j<b->count;j++) out=join(out,blocks[b->succ[j]].in);
            Bits in=join(b->use,minus(out,b->def));
            if(!equal(in,b->in)||!equal(out,b->out)) dirty=true;
            b->in=in; b->out=out;
        }
    }
    RegBytecode* result=FrontendArena__alloc(&arena,(size_t)n*sizeof(*result));
    if(!result) goto done;
    memcpy(result,words,(size_t)n*sizeof(*result));
    /* One reusable scratch region sized from the actual largest block and
     * its incoming/defined intervals, not a worst-case array per function. */
    unsigned largest=0,capacity=0;
    for(unsigned i=0;i<nb;i++) {
        unsigned width=(unsigned)(blocks[i].end-blocks[i].start);
        if(width>largest) largest=width;
        unsigned count=blocks[i].definitions;
        for(unsigned r=base;r<used_high;r++) count+=has(blocks[i].in,r);
        if(count>capacity) capacity=count;
    }
    if(capacity>RA_MAX_INTERVALS) capacity=RA_MAX_INTERVALS;
    OperandIds* ids=FrontendArena__alloc(&arena,largest*sizeof(*ids));
    Interval* intervals=FrontendArena__alloc(&arena,(capacity+1u)*sizeof(*intervals));
    unsigned budget=RA_MAX_WORK;
    if(ids&&intervals) for(unsigned i=0;i<nb&&budget;i++)
        (void)allocate_block(code,co,words,result,&blocks[i],base,used_high,intervals,capacity,ids,&budget);
    unsigned high=base;
    for(int pc=0;pc<n;pc++) {
        Access e; if(!access(result[pc],limit,&e)) goto done;
        Bits touched=join(join(e.read,e.write),e.window);
        high=high_reg(touched,high,limit);
    }
    if(high>=limit) goto done;
    publish(code,result,high);
    changed=true;
done:
    FrontendArena__destroy(&arena);
    if(!changed && used_high<limit) {
        publish(code,words,used_high);
        changed=true;
    }
    return changed;
}

#else
bool PyHirRegAlloc__compact(RegCode* code, const CodeObject* co) { (void)code; (void)co; return false; }
#endif
