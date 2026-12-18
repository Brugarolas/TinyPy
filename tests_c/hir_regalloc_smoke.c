#include "tinypy/compiler/hir_regalloc.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void* py_malloc(size_t size) { return malloc(size); }
void* py_realloc(void* ptr,size_t size) { return realloc(ptr,size); }
void py_free(void* ptr) { free(ptr); }

#define W(op,a,b,c) RBC_ABC(RBC_##op,a,b,c)
#define I(a,x) RBC_ASBX(RBC_LOAD_I16,a,x)
#define J(op,a,x) RBC_ASBX(RBC_##op,a,x)
#define COUNT(a) (sizeof(a)/sizeof((a)[0]))

static RegCode make_code(RegBytecode* words,unsigned n,unsigned base,unsigned regs) {
    RegCode code={0};
    code.code=(c11_vector){words,(int)n,(int)n,sizeof(RegBytecode)};
    code.temp_base=(uint16_t)base;
    code.nregs=(uint16_t)regs;
    return code;
}

/* A small independent interpreter for the scalar and window subset used by
 * the differential tests. Arithmetic uses unsigned wrap to avoid C UB. */
static uint64_t evaluate(const RegCode* code,uint64_t flag) {
    uint64_t r[256]={0}; r[0]=flag;
    const RegBytecode* words=code->code.data;
    int pc=0;
    for(unsigned steps=0;steps<10000;steps++) {
        assert(pc>=0&&pc<code->code.length);
        RegBytecode w=words[pc]; unsigned a=RBC_A(w),b=RBC_B(w),c=RBC_C(w);
        switch(RBC_OP(w)) {
        case RBC_LOAD_I16: r[a]=(uint64_t)(int64_t)RBC_SBX(w); break;
        case RBC_LOAD_NIL: r[a]=0; break;
        case RBC_MOVE: r[a]=r[b]; break;
        case RBC_ADD: r[a]=r[b]+r[c]; break;
        case RBC_BITXOR: r[a]=r[b]^r[c]; break;
        case RBC_ADD_I8: r[a]=r[b]+(uint64_t)(int64_t)RBC_I8(w); break;
        case RBC_BUILD_TUPLE: {
            uint64_t h=1;
            for(unsigned k=0;k<c;k++) h=h*UINT64_C(1099511628211)+r[b+k];
            r[a]=h; break;
        }
        case RBC_CALL: {
            uint64_t h=0;
            for(unsigned k=0;k<2u+b+2u*c;k++) h=h*31+r[a+k];
            r[a]=h; break;
        }
        case RBC_JUMP: pc+=RBC_SBX(w); continue;
        case RBC_JUMP_IF_FALSE: if(!r[a]) { pc+=RBC_SBX(w); continue; } break;
        case RBC_CMP_I8_BRANCH: {
            RegBytecode ext=words[pc+1];
            assert(RBC_OP(ext)==RBC_SUPER_DATA);
            bool take=r[a]==(uint64_t)(int64_t)(int8_t)b;
            pc=take?pc+1+RBC_SBX(ext):pc+2+RBC_A(ext);
            continue;
        }
        case RBC_RETURN: return r[a];
        default: assert(!"unexpected instruction");
        }
        pc++;
    }
    assert(!"runaway program"); return 0;
}

static void check_semantics(RegBytecode* words,unsigned n,unsigned base,unsigned regs,unsigned expected) {
    RegBytecode copy[512]; assert(n<=COUNT(copy)); memcpy(copy,words,n*sizeof(*words));
    RegCode old=make_code(copy,n,base,regs),code=make_code(words,n,base,regs);
    bool changed=PyHirRegAlloc__compact(&code,NULL);
    if(code.nregs!=expected) fprintf(stderr,"expected %u got %u (old %u, %u words)\n",expected,code.nregs,regs,n);
    assert(changed==(expected<regs)); assert(code.nregs==expected);
    assert(code.temp_base==base&&code.code.length==(int)n);
    assert(evaluate(&old,0)==evaluate(&code,0)); assert(evaluate(&old,1)==evaluate(&code,1));
}

static void windows_and_splitting(void) {
    RegBytecode words[]={I(8,7),I(9,8),W(BUILD_TUPLE,10,8,2),W(RETURN,10,0,0)};
    check_semantics(words,COUNT(words),2,11,5);
    assert(RBC_B(words[2])==2&&RBC_A(words[2])==4);
    RegBytecode moves[]={I(8,7),W(MOVE,9,8,0),W(RETURN,9,0,0)};
    check_semantics(moves,COUNT(moves),2,10,3);
    assert(RBC_A(moves[1])==RBC_B(moves[1]));
    /* The original high register has distinct lifetimes. One may join a
     * window while the later independent one is allocated elsewhere. */
    RegBytecode split[]={I(8,7),I(9,8),W(BUILD_TUPLE,10,8,2),I(8,9),
                         W(ADD,11,8,10),W(RETURN,11,0,0)};
    check_semantics(split,COUNT(split),2,12,5);
    assert(RBC_A(split[0])==RBC_B(split[2]));
}

static void branches(void) {
    RegBytecode words[]={I(8,7),J(JUMP_IF_FALSE,0,3),I(9,8),J(JUMP,0,2),I(9,9),
                         W(ADD,10,8,9),W(RETURN,10,0,0)};
    check_semantics(words,COUNT(words),2,11,10);
    assert(RBC_A(words[0])==8&&RBC_A(words[2])==9&&RBC_A(words[4])==9);
    RegBytecode fused[]={I(8,0),W(CMP_I8_BRANCH,8,0,0),J(SUPER_DATA,0,3),
                         I(9,1),J(JUMP,0,2),I(9,2),W(RETURN,9,0,0)};
    check_semantics(fused,COUNT(fused),2,11,10);
    assert(fused[2]==J(SUPER_DATA,0,3));
}

static void calls(void) {
    RegBytecode words[]={I(8,7),I(10,8),W(LOAD_NIL,11,0,0),W(CALL,10,0,0),
                         W(ADD,9,8,10),W(RETURN,9,0,0)};
    RegBytecode lend[COUNT(words)]; memcpy(lend,words,sizeof(words));
    check_semantics(words,COUNT(words),2,12,5);
    assert(RBC_A(words[2])==RBC_A(words[3])+1u);
    RegCode code=make_code(lend,COUNT(lend),2,12);
    uint8_t flags[COUNT(lend)]={0}; flags[3]=1;
    int32_t ips[COUNT(lend)]={0,1,2,3,4,5};
    code.inplace_calls=flags;
    code.source_ip=(c11_vector){ips,(int)COUNT(ips),(int)COUNT(ips),sizeof(int32_t)};
    CodeObject co={0}; co.source_words.length=(int)COUNT(ips);
    assert(PyHirRegAlloc__compact(&code,&co));
    assert(code.nregs==11&&RBC_A(lend[3])==9&&RBC_A(lend[0])==8);
    assert(evaluate(&code,0)==evaluate(&(RegCode){.code={words,(int)COUNT(words),(int)COUNT(words),sizeof(RegBytecode)}},0));
}

static uint32_t random_state=UINT32_C(0xb251b932);
static unsigned random_reg(void) {
    random_state^=random_state<<13; random_state^=random_state>>17; random_state^=random_state<<5;
    return 2u+random_state%14u;
}

static void differential(void) {
    unsigned improved=0;
    for(unsigned trial=0;trial<1000;trial++) {
        RegBytecode words[80],original[80]; unsigned n=0;
        for(unsigned r=2;r<16;r++) words[n++]=I(r,(int)random_reg());
        for(unsigned i=0;i<50;i++) {
            unsigned a=random_reg(),b=random_reg(),c=random_reg();
            switch(random_state%4u) {
            case 0: words[n++]=W(MOVE,a,b,0); break;
            case 1: words[n++]=W(ADD,a,b,c); break;
            case 2: words[n++]=W(BITXOR,a,b,c); break;
            default: words[n++]=W(ADD_I8,a,b,129); break;
            }
        }
        words[n++]=W(RETURN,random_reg(),0,0);
        memcpy(original,words,n*sizeof(*words));
        RegCode old=make_code(original,n,2,16),code=make_code(words,n,2,16);
        improved+=PyHirRegAlloc__compact(&code,NULL);
        assert(code.nregs<=16&&evaluate(&old,0)==evaluate(&code,0));
    }
    assert(improved>0);
    printf("HIR register allocation: 1000 differential cases (%u smaller frames)\n",improved);
}

static void canonical_reuse(void) {
#if TINYPY_HIR_REUSE_CANONICAL
    RegBytecode words[]={I(8,7),W(RETURN,8,0,0)};
    RegCode code=make_code(words,COUNT(words),6,9);
    CodeObject co={0}; co.nlocals=2;
    assert(PyHirRegAlloc__compact(&code,&co));
    assert(code.nregs==3&&code.temp_base==3&&RBC_A(words[0])==2);
    assert(evaluate(&code,0)==7);
#endif
}

static void tail_and_fallback(void) {
    RegBytecode words[]={I(2,7),W(RETURN,2,0,0)};
    check_semantics(words,COUNT(words),2,256,3);
    RegBytecode special[]={I(8,7),W(RETURN,8,0,0)};
    RegCode code=make_code(special,COUNT(special),2,9);
    code.suspendable=true;
    assert(!PyHirRegAlloc__compact(&code,NULL)&&code.nregs==9);
    code.suspendable=false; code.has_handlers=true;
    assert(!PyHirRegAlloc__compact(&code,NULL)&&code.nregs==9);
    code.has_handlers=false; special[1]=W(LOAD_GLOBAL_IC,8,0,0);
    assert(!PyHirRegAlloc__compact(&code,NULL)&&code.nregs==9);
}

/* Three-address attribute forms keep their object register (C & 0x7F with
 * the high bit set) attached to its renamed producer. An in-place form with a
 * wide name index (C < 0x80) is never mistaken for one. */
static void three_address_attrs(void) {
#if TINYPY_REG_THREE_ADDRESS
    RegBytecode words[]={I(8,7),
        RBC_ATTR3(RBC_LOAD_ATTR,10,0,8),     /* r10 = r8.name0 */
        RBC_ATTR3(RBC_LOAD_METHOD,11,1,10),  /* r11, r12 = r10.name1 */
        RBC_ATTR3(RBC_STORE_ATTR,11,2,10),   /* r10.name2 = r11 */
        RBC_ABX(RBC_LOAD_ATTR,11,300),       /* in place, name 300 */
        W(RETURN,11,0,0)};
    RegCode code=make_code(words,COUNT(words),2,13);
    assert(PyHirRegAlloc__compact(&code,NULL) && code.nregs<13);
    unsigned c8=RBC_A(words[0]),c10=RBC_A(words[1]),c11=RBC_A(words[2]);
    assert(RBC_ATTR_IS3(words[1]) && RBC_ATTR_NAME(words[1])==0 && RBC_ATTR_OBJECT(words[1],0)==c8);
    assert(RBC_ATTR_IS3(words[2]) && RBC_ATTR_NAME(words[2])==1 && RBC_ATTR_OBJECT(words[2],0)==c10);
    assert(RBC_A(words[3])==c11 && RBC_ATTR_NAME(words[3])==2 && RBC_ATTR_OBJECT(words[3],0)==c10);
    assert(!RBC_ATTR_IS3(words[4]) && RBC_ATTR_NAME(words[4])==300 && RBC_A(words[4])==c11);
    assert(RBC_A(words[5])==c11);
#endif
}

int main(void) {
    windows_and_splitting(); branches(); calls(); differential(); canonical_reuse(); tail_and_fallback();
    three_address_attrs();
    puts("HIR register allocation smoke: ok"); return 0;
}
