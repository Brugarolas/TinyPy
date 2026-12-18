#include "tinypy/compiler/hir_ssa.h"
#include "tinypy/compiler/hir.h"
#include "tinypy/compiler/hir_parser.h"
#include "tinypy/compiler/hir_opt.h"
#include "tinypy/compiler/hir_locals.h"
#include "tinypy/compiler/hir_ea.h"
#include "tinypy/compiler/hir_control.h"
#include "tinypy/compiler/hir_dominance.h"
#include "tinypy/compiler/hir_gvn.h"
#include "tinypy/compiler/arena.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

void* py_malloc(size_t n) { return malloc(n); }
void* py_realloc(void* p, size_t n) { return realloc(p, n); }
void py_free(void* p) { free(p); }
#define OP(op, arg) {OP_##op, (uint16_t)(arg)}
#define COUNT(a) (sizeof(a)/sizeof((a)[0]))

static void build(FrontendArena* arena, CodeObject* co, Bytecode* code, size_t count,
                  PyHirCfg* cfg, PyHirSsa* ssa) {
    *co = (CodeObject){0};
    co->source_words = (c11_vector){code,(int)count,(int)count,sizeof(Bytecode)};
    co->nlocals = 2;
    PyHirCfgError error;
    assert(PyHirCfg__build(cfg,arena,co,3,&error));
    assert(PyHirSsa__build(ssa,arena,cfg));
    assert(PyHirSsa__verify(ssa));
}

static void diamond(void) {
    Bytecode code[] = {
        OP(LOAD_FAST,0), OP(POP_JUMP_IF_FALSE,3), OP(LOAD_SMALL_INT,7),
        OP(JUMP_FORWARD,2), OP(LOAD_TRUE,0), OP(UNARY_NOT,0), OP(RETURN_VALUE,0),
    };
    FrontendArena arena = {0}; CodeObject co; PyHirCfg cfg; PyHirSsa s;
    build(&arena,&co,code,COUNT(code),&cfg,&s);
    PyHirValueId id = s.operands[s.ops[5].operand_base];
    assert(!PyHirSsa__fact(&s, id).exact && PyHirSsa__fact(&s, id).truth == PY_HIR_TRUTH_TRUE);
    assert(PyHirSsa__fact(&s, id).types == (PY_HIR_T_INT | PY_HIR_T_BOOL));
    assert(s.ops[5].folded_truth == PY_HIR_TRUTH_FALSE && s.ops[5].effects == 0);
    assert(s.ops[1].folded_truth == PY_HIR_TRUTH_UNKNOWN);
    assert(s.ops[0].effects & PY_HIR_EFFECT_RAISE);
    s.operands[s.ops[5].operand_base] = 0;
    assert(!PyHirSsa__verify(&s));
    FrontendArena__reset(&arena);
    code[4].op = OP_LOAD_FALSE;
    build(&arena,&co,code,COUNT(code),&cfg,&s);
    assert(s.ops[5].folded_truth == PY_HIR_TRUTH_UNKNOWN);
    assert(s.ops[5].effects == 0); /* Union of int/bool has non-calling truth. */
    FrontendArena__destroy(&arena);
}

static void structural_graph(void) {
    Bytecode code[] = {
        OP(LOAD_FAST,0), OP(POP_JUMP_IF_FALSE,3), OP(LOAD_SMALL_INT,7),
        OP(JUMP_FORWARD,2), OP(LOAD_TRUE,0), OP(UNARY_NOT,0), OP(RETURN_VALUE,0),
    };
    FrontendArena arena = {0}, scratch = {0};
    CodeObject co; PyHirCfg cfg; PyHirSsa full, structural;
    build(&arena,&co,code,COUNT(code),&cfg,&full);
    assert(PyHirSsa__build_structural(&structural,&scratch,&cfg));
    assert(!structural.fact_meta && !structural.locals && !structural.control);
    assert(PyHirSsa__verify(&structural));
    assert(structural.value_count == full.value_count);
    assert(structural.operand_count == full.operand_count);
    for(uint32_t i=0;i<full.operand_count;++i)
        assert(structural.operands[i] == full.operands[i]);
    for(size_t i=0;i<COUNT(code);++i) {
        const PyHirSsaOp* a = &full.ops[i];
        const PyHirSsaOp* b = &structural.ops[i];
        assert(a->present == b->present && a->opcode == b->opcode && a->arg == b->arg);
        assert(a->operand_base == b->operand_base && a->operand_count == b->operand_count);
        assert(a->result_base == b->result_base && a->result_count == b->result_count);
    }
    FrontendArena__destroy(&scratch);
    FrontendArena__destroy(&arena);
}

static void chained_comparison(void) {
    Bytecode code[] = {
        OP(LOAD_SMALL_INT,1), OP(LOAD_FAST,0), OP(SHORTCUT_IF_FALSE_OR_POP,3),
        OP(POP_TOP,0), OP(LOAD_FALSE,0), OP(UNARY_NOT,0), OP(RETURN_VALUE,0),
    };
    FrontendArena arena = {0}; CodeObject co; PyHirCfg cfg; PyHirSsa s;
    build(&arena,&co,code,COUNT(code),&cfg,&s);
    PyHirSsaBlock* b = &s.blocks[0];
    assert(s.operands[b->edges[0].argument_base] == s.ops[0].result_base);
    assert(s.operands[b->edges[1].argument_base] == s.ops[2].result_base);
    assert(s.ops[5].folded_truth == PY_HIR_TRUTH_TRUE);
    assert(PyHirSsa__fact(&s, s.ops[2].result_base).type == tp_bool);
    FrontendArena__destroy(&arena);
}

static void loop(void) {
    Bytecode code[] = {
        OP(LOAD_FAST,0), OP(GET_ITER,0), OP(FOR_ITER,4), OP(STORE_FAST,1),
        OP(NO_OP,0), OP(LOOP_CONTINUE,-3), OP(LOAD_NONE,0), OP(UNARY_NOT,0), OP(RETURN_VALUE,0),
    };
    FrontendArena arena = {0}; CodeObject co; PyHirCfg cfg; PyHirSsa s;
    build(&arena,&co,code,COUNT(code),&cfg,&s);
    assert(s.ops[2].result_count == 1);
    assert(s.blocks[1].edges[0].argument_count == 2);
    assert(s.blocks[1].edges[1].argument_count == 0);
    assert(s.ops[7].folded_truth == PY_HIR_TRUTH_TRUE);
    FrontendArena__destroy(&arena);
}

static void shuffles_and_effects(void) {
    Bytecode code[] = {
        OP(LOAD_TRUE,0), OP(LOAD_FALSE,0), OP(DUP_TOP_TWO,0), OP(ROT_THREE,0),
        OP(ROT_TWO,0), OP(BUILD_LIST,4), OP(UNPACK_SEQUENCE,4), OP(POP_TOP,0),
        OP(POP_TOP,0), OP(POP_TOP,0), OP(UNARY_NOT,0), OP(RETURN_VALUE,0),
    };
    FrontendArena arena = {0}; CodeObject co; PyHirCfg cfg; PyHirSsa s;
    build(&arena,&co,code,COUNT(code),&cfg,&s);
    assert(s.ops[5].result_count == 1 && s.ops[6].result_count == 4);
    for(int i=2;i<=4;++i) assert(s.ops[i].opcode==OP_NO_OP && !s.ops[i].operand_count && !s.ops[i].result_count);
    for(int i=7;i<=9;++i) assert(s.ops[i].opcode==OP_NO_OP && !s.ops[i].operand_count && !s.ops[i].result_count);
    assert(PyHirSsa__fact(&s, s.ops[5].result_base).type == tp_list);
    assert(s.ops[10].folded_truth == PY_HIR_TRUTH_UNKNOWN);
    assert(PyHirSsa__effects(OP_BINARY_ADD) & PY_HIR_EFFECT_CALL);
    assert(PyHirSsa__effects(OP_LOAD_ATTR) & PY_HIR_EFFECT_WRITE_HEAP);
    assert(PyHirSsa__effects(OP_BUILD_LIST) & PY_HIR_EFFECT_ALLOCATE);
    assert(PyHirSsa__effects(OP_YIELD_VALUE) & PY_HIR_EFFECT_SUSPEND);
    FrontendArena__destroy(&arena);
}

static void dead_branch(void) {
    Bytecode code[] = {
        OP(LOAD_FALSE,0), OP(POP_JUMP_IF_FALSE,3), OP(LOAD_SMALL_INT,7),
        OP(JUMP_FORWARD,2), OP(LOAD_SMALL_INT,8), OP(RETURN_VALUE,0),
    };
    FrontendArena arena = {0}; CodeObject co; PyHirCfg cfg; PyHirSsa s;
    build(&arena,&co,code,COUNT(code),&cfg,&s);
    uint8_t live[4]; int32_t work[4];
    assert(cfg.block_count == 4);
    assert(s.ops[1].folded_truth == PY_HIR_TRUTH_FALSE);
    PyHirSsa__reachable(&s,live,work);
    assert(live[0] && !live[1] && live[2] && live[3]);
    FrontendArena__destroy(&arena);
}

static void suspension(void) {
    Bytecode code[] = {OP(LOAD_NONE,0), OP(YIELD_VALUE,0), OP(RETURN_VALUE,BC_RETURN_VIRTUAL)};
    CodeObject co = {0}; co.source_words = (c11_vector){code,3,3,sizeof(Bytecode)};
    FrontendArena arena = {0}; PyHirCfg cfg; PyHirCfgError error; PyHirSsa s;
    assert(PyHirCfg__build(&cfg,&arena,&co,0,&error));
    assert(PyHirSsa__build(&s,&arena,&cfg));
    assert(s.opaque_control && s.control && PyHirSsa__verify(&s));
    assert(s.control->ops[1].resume_ip==2 && s.control->ops[1].resume_depth==0);
    PyHirStateValue state;
    assert(PyHirControl__edge_count(s.control,&s,1,true)==2);
    assert(PyHirControl__edge_value(s.control,&s,1,true,0,&state));
    assert(state.id>s.value_count && state.kind==PY_HIR_STATE_SENT);
    assert(PyHirControl__edge_value(s.control,&s,1,true,1,&state));
    assert(state.kind==PY_HIR_STATE_THROWING);
    assert(!PyHirControl__edge_value(s.control,&s,1,true,2,&state));
    assert(!PyHirControl__edge_count(s.control,&s,1,false));
    PyHirRewrite plan[3]; uint8_t live[4], params[4];
#if TINYPY_HIR_SPECIAL_SCCP && TINYPY_HIR_OPTIMIZE
    assert(PyHirOpt__plan(&s,&arena,plan,live,params));
#else
    assert(!PyHirOpt__plan(&s,&arena,plan,live,params));
#endif
    FrontendArena__destroy(&arena);
}

#if TINYPY_HIR_OPTIMIZE
static void sccp_pruned_merge(void) {
    Bytecode code[] = {
        OP(LOAD_TRUE,0), OP(POP_JUMP_IF_FALSE,3), OP(LOAD_SMALL_INT,1),
        OP(JUMP_FORWARD,2), OP(LOAD_NONE,0), OP(UNARY_NOT,0), OP(RETURN_VALUE,0),
    };
    BytecodeEx ex[COUNT(code)] = {0};
    FrontendArena arena={0}; CodeObject co; PyHirCfg cfg; PyHirSsa s;
    build(&arena,&co,code,COUNT(code),&cfg,&s);
    co.source_locations = (c11_vector){ex,COUNT(ex),COUNT(ex),sizeof(*ex)};
    assert(s.ops[5].folded_truth == PY_HIR_TRUTH_FALSE);
    PyHirRewrite plan[COUNT(code)]; uint8_t live[COUNT(code)+1], params[COUNT(code)+1];
    assert(PyHirOpt__parameter_count(&cfg) == 1);
    assert(PyHirOpt__plan(&s,&arena,plan,live,params));
    assert(plan[0].kind == PY_HIR_DROP_VALUE && plan[1].kind == PY_HIR_FOLD_BRANCH);
    assert(plan[2].kind == PY_HIR_DROP_VALUE && plan[5].kind == PY_HIR_FOLD_BOOL);
    assert(!live[2] && !params[0]);
    FrontendArena__destroy(&arena);
}

static void sccp_loop_widening(void) {
    /* The first header visit has True, but the backedge supplies False.
     * The solver must reopen the exit edge before publishing the plan. */
    Bytecode code[] = {
        OP(LOAD_TRUE,0), OP(DUP_TOP,0), OP(POP_JUMP_IF_FALSE,4), OP(POP_TOP,0),
        OP(LOAD_FALSE,0), OP(JUMP_FORWARD,-4), OP(RETURN_VALUE,0),
    };
    FrontendArena arena={0}; CodeObject co; PyHirCfg cfg; PyHirSsa s;
    build(&arena,&co,code,COUNT(code),&cfg,&s);
    assert(s.ops[2].folded_truth == PY_HIR_TRUTH_UNKNOWN);
    uint8_t live[COUNT(code)+1]; int32_t work[COUNT(code)+1];
    PyHirSsa__reachable(&s,live,work);
    for(int b=0;b<cfg.block_count;++b) assert(live[b]);
    FrontendArena__destroy(&arena);
}

static void sccp_short_circuit(void) {
    Bytecode code[] = {OP(LOAD_FALSE,0),OP(JUMP_IF_TRUE_OR_POP,2),OP(LOAD_SMALL_INT,5),
                       OP(UNARY_INVERT,0),OP(RETURN_VALUE,0)};
    FrontendArena arena={0}; CodeObject co; PyHirCfg cfg; PyHirSsa s;
    build(&arena,&co,code,COUNT(code),&cfg,&s);
    assert(s.ops[1].folded_truth == PY_HIR_TRUTH_FALSE);
    PyHirFact value = PyHirSsa__fact(&s, s.ops[3].result_base);
    assert(value.integer_known && value.integer == -6);
    FrontendArena__destroy(&arena);
}

static void dse_source_boundaries(void) {
    Bytecode code[] = {OP(LOAD_SMALL_INT,1),OP(STORE_FAST,0),OP(LOAD_SMALL_INT,2),OP(STORE_FAST,0),
                       OP(LOAD_FAST,0),OP(RETURN_VALUE,0)};
    BytecodeEx ex[COUNT(code)] = {0};
    FrontendArena arena={0}; CodeObject co={0}; PyHirCfg cfg; PyHirSsa s; PyHirCfgError error;
    co.source_words=(c11_vector){code,COUNT(code),COUNT(code),sizeof(Bytecode)};
    co.source_locations=(c11_vector){ex,COUNT(ex),COUNT(ex),sizeof(*ex)};
    co.nlocals=2;
    PyHirRewrite plan[COUNT(code)]; uint8_t live[COUNT(code)+1], params[COUNT(code)+1];
    for(int different=0;different<2;++different) {
        if(different) ex[2].lineno=ex[3].lineno=ex[4].lineno=ex[5].lineno=1;
        assert(PyHirCfg__build(&cfg,&arena,&co,0,&error) && PyHirSsa__build(&s,&arena,&cfg));
        assert(PyHirOpt__plan(&s,&arena,plan,live,params));
#if !TINYPY_ENABLE_WATCHDOG && TINYPY_HIR_FRAME_DSE && TINYPY_HIR_DIRECT_LOWER
        /* Both cases now have a trace replay record when lowered. */
        assert(plan[0].kind==PY_HIR_DROP_VALUE && plan[1].kind==PY_HIR_DROP_STORE);
#else
        assert(plan[0].kind==PY_HIR_KEEP && plan[1].kind==PY_HIR_KEEP);
#endif
        assert(plan[2].kind==PY_HIR_KEEP && plan[3].kind==PY_HIR_KEEP);
        FrontendArena__reset(&arena);
    }
    FrontendArena__destroy(&arena);
}

#endif

#if TINYPY_HIR_LOCAL_SSA && TINYPY_HIR_OPTIMIZE
static void local_versions(void) {
    Bytecode code[] = {OP(LOAD_SMALL_INT,1),OP(STORE_FAST,0),OP(LOAD_FAST,0),
                       OP(UNARY_NOT,0),OP(RETURN_VALUE,0)};
    BytecodeEx ex[COUNT(code)] = {0};
    CodeObject co = {0};
    co.source_words = (c11_vector){code,COUNT(code),COUNT(code),sizeof(Bytecode)};
    co.source_locations = (c11_vector){ex,COUNT(ex),COUNT(ex),sizeof(*ex)};
    co.nlocals=2;
    FrontendArena arena={0}; PyHirCfg cfg; PyHirSsa s; PyHirCfgError error;
    assert(PyHirCfg__build(&cfg,&arena,&co,0,&error));
    assert(PyHirSsa__build(&s,&arena,&cfg));
    assert(s.locals && PyHirLocals__verify(s.locals,&s));
    const PyHirLocals* l=s.locals;
    uint32_t version=l->ops[1].write;
    const PyHirLocalDef* def=PyHirLocals__definition(l,version);
    assert(def && def->kind==PY_HIR_LOCAL_STORE);
    assert(def->operand==s.ops[0].result_base);
    assert(l->ops[2].read==version && PyHirLocals__literal_source(&s,2)==0);
    /* The ordinary SCCP solution must not assume a debugger-visible binding. */
    assert(!s.ops[3].folded_truth);
    PyHirRewrite plan[COUNT(code)]; uint8_t live[COUNT(code)+1], params[COUNT(code)+1];
    assert(PyHirOpt__plan(&s,&arena,plan,live,params));
    assert(plan[3].kind==PY_HIR_FOLD_LOCAL_BOOL && plan[3].immediate==0);
    l->ops[2].read=0;
    assert(!PyHirSsa__verify(&s));
    l->ops[2].read=version;
    assert(PyHirSsa__verify(&s));
    FrontendArena__reset(&arena);
    ex[2].lineno=2; ex[3].lineno=2; ex[4].lineno=2;
    assert(PyHirCfg__build(&cfg,&arena,&co,0,&error));
    assert(PyHirSsa__build(&s,&arena,&cfg));
    assert(s.locals && s.locals->ops[2].before);
    assert(PyHirLocals__literal_source(&s,2)==-1);
    FrontendArena__destroy(&arena);
}

static void local_edge_versions(void) {
    Bytecode code[] = {OP(LOAD_FAST,1),OP(POP_JUMP_IF_FALSE,4),
                       OP(LOAD_SMALL_INT,1),OP(STORE_FAST,0),OP(JUMP_FORWARD,3),
                       OP(LOAD_SMALL_INT,2),OP(STORE_FAST,0),OP(LOAD_FAST,0),OP(RETURN_VALUE,0)};
    BytecodeEx ex[COUNT(code)] = {0};
    CodeObject co={0}; co.nlocals=2;
    co.source_words=(c11_vector){code,COUNT(code),COUNT(code),sizeof(Bytecode)};
    co.source_locations=(c11_vector){ex,COUNT(ex),COUNT(ex),sizeof(*ex)};
    FrontendArena arena={0}; PyHirCfg cfg; PyHirSsa s; PyHirCfgError error;
    assert(PyHirCfg__build(&cfg,&arena,&co,2,&error));
    assert(PyHirSsa__build(&s,&arena,&cfg) && s.locals);
    const PyHirLocals* l=s.locals;
    assert(cfg.block_count==4);
    assert(l->arguments[l->blocks[1].argument_base[0]]==l->ops[3].write);
    assert(l->arguments[l->blocks[2].argument_base[0]]==l->ops[6].write);
    assert(l->ops[7].read==l->blocks[3].parameter_base && !l->ops[7].before);
    assert(l->ops[3].write!=l->ops[6].write);
    FrontendArena__destroy(&arena);
}
#endif

#if TINYPY_HIR_GLOBAL_EA && TINYPY_HIR_OPTIMIZE
static void global_escape(void) {
    Bytecode code[] = {OP(LOAD_FAST,0),OP(POP_JUMP_IF_FALSE,5),
                       OP(LOAD_SMALL_INT,1),OP(LOAD_SMALL_INT,2),OP(BUILD_TUPLE,2),OP(JUMP_FORWARD,4),
                       OP(LOAD_SMALL_INT,3),OP(LOAD_SMALL_INT,4),OP(BUILD_LIST,2),
                       OP(UNPACK_SEQUENCE,2),OP(STORE_FAST,0),OP(STORE_FAST,1),OP(LOAD_FAST,0),OP(RETURN_VALUE,0)};
    BytecodeEx ex[COUNT(code)]={0};
    CodeObject co={0}; co.nlocals=2;
    co.source_words=(c11_vector){code,COUNT(code),COUNT(code),sizeof(Bytecode)};
    co.source_locations=(c11_vector){ex,COUNT(ex),COUNT(ex),sizeof(*ex)};
    FrontendArena arena={0}; PyHirCfg cfg; PyHirSsa s; PyHirCfgError error;
    assert(PyHirCfg__build(&cfg,&arena,&co,3,&error));
    assert(PyHirSsa__build(&s,&arena,&cfg));
    PyHirRewrite plan[COUNT(code)]; uint8_t live[COUNT(code)+1], params[COUNT(code)+1];
    assert(PyHirOpt__plan(&s,&arena,plan,live,params));
    assert(PyHirEa__plan(&s,&arena,plan,params,NULL)==2);
    assert(plan[4].kind==PY_HIR_VIRTUAL_BUILD && plan[8].kind==PY_HIR_VIRTUAL_BUILD);
    assert(plan[9].kind==PY_HIR_VIRTUAL_UNPACK && !params[0]);
    /* A real value on an incoming edge is not a virtual allocation. */
    FrontendArena__reset(&arena);
    code[6].op=OP_NO_OP; code[7].op=OP_NO_OP; code[8].op=OP_LOAD_FAST; code[8].arg=1;
    assert(PyHirCfg__build(&cfg,&arena,&co,3,&error));
    assert(PyHirSsa__build(&s,&arena,&cfg));
    assert(PyHirOpt__plan(&s,&arena,plan,live,params));
    assert(PyHirEa__plan(&s,&arena,plan,params,NULL)==0);
    FrontendArena__destroy(&arena);
}
#endif

#if TINYPY_HIR_GVN && TINYPY_HIR_OPTIMIZE && !TINYPY_ENABLE_WATCHDOG
static void common_expression(void) {
    Bytecode code[]={OP(LOAD_CONST,0),OP(LOAD_CONST,0),OP(IS_OP,0),
                     OP(LOAD_CONST,0),OP(LOAD_CONST,0),OP(IS_OP,0),
                     OP(BINARY_ADD,0),OP(RETURN_VALUE,0)};
    BytecodeEx ex[COUNT(code)]={0};
    py_TValue constant={.type=tp_str,._chars="a"};
    FrontendArena arena={0}; CodeObject co; PyHirCfg cfg; PyHirSsa s;
    co=(CodeObject){0};
    co.source_words=(c11_vector){code,COUNT(code),COUNT(code),sizeof(Bytecode)};
    co.source_locations=(c11_vector){ex,COUNT(ex),COUNT(ex),sizeof(*ex)};
    co.consts=(c11_vector){&constant,1,1,sizeof(constant)};
    PyHirCfgError error;
    assert(PyHirCfg__build(&cfg,&arena,&co,0,&error));
    assert(PyHirSsa__build(&s,&arena,&cfg));
    PyHirRewrite plan[COUNT(code)]; uint8_t live[COUNT(code)+1], params[COUNT(code)+1];
    assert(PyHirOpt__plan(&s,&arena,plan,live,params));
    assert(plan[2].kind==PY_HIR_KEEP && plan[5].kind==PY_HIR_KEEP);
    PyHirGvn__plan(&s,&arena,plan,live,params);
    assert(plan[5].kind==PY_HIR_REUSE_VALUE && plan[5].value==s.ops[2].result_base && plan[5].legacy_index==0);
    FrontendArena__destroy(&arena);
}
#endif

static void saved_operands(void) {
    Bytecode code[]={OP(LOAD_SMALL_INT,5),OP(LOAD_NONE,0),OP(YIELD_VALUE,0),OP(RETURN_VALUE,0)};
    FrontendArena arena={0}; CodeObject co; PyHirCfg cfg; PyHirSsa s;
    build(&arena,&co,code,COUNT(code),&cfg,&s);
    PyHirStateValue state;
    assert(s.control && s.control->ops[2].resume_depth==1);
    assert(PyHirControl__edge_count(s.control,&s,2,true)==5);
    assert(PyHirControl__edge_value(s.control,&s,2,true,0,&state));
    assert(state.kind==PY_HIR_STATE_LOCAL && state.slot==0);
    assert(PyHirControl__edge_value(s.control,&s,2,true,2,&state));
    assert(state.kind==PY_HIR_STATE_SAVED_OPERAND && state.saved_operand==s.ops[0].result_base);
    s.control->resume_operands[0]=0;
    assert(!PyHirSsa__verify(&s));
    FrontendArena__destroy(&arena);
}

static void split_fact_storage(void) {
    Bytecode code[] = {OP(LOAD_TRUE, 0), OP(UNARY_NOT, 0), OP(RETURN_VALUE, 0)};
    FrontendArena arena = {0}; CodeObject co; PyHirCfg cfg; PyHirSsa s;
    build(&arena, &co, code, COUNT(code), &cfg, &s);
    assert(s.fact_meta && !s.fact_integers);
    assert(PyHirSsa__fact(&s, s.ops[1].result_base).truth == PY_HIR_TRUTH_FALSE);
    FrontendArena__reset(&arena);
    py_TValue constant = {0};
    constant.type = tp_int;
    constant._i64 = INT64_MIN;
    Bytecode integer_code[] = {OP(LOAD_CONST, 0), OP(UNARY_INVERT, 0), OP(RETURN_VALUE, 0)};
    co.source_words = (c11_vector){integer_code, 3, 3, sizeof(Bytecode)};
    co.consts = (c11_vector){&constant, 1, 1, sizeof(constant)};
    PyHirCfgError error;
    assert(PyHirCfg__build(&cfg, &arena, &co, 3, &error));
    assert(PyHirSsa__build(&s, &arena, &cfg));
    assert(s.fact_meta && s.fact_integers);
    PyHirFact f = PyHirSsa__fact(&s, s.ops[0].result_base);
    assert(f.integer_known && f.integer == INT64_MIN);
#if TINYPY_HIR_OPTIMIZE
    f = PyHirSsa__fact(&s, s.ops[1].result_base);
    assert(f.integer_known && f.integer == INT64_MAX);
#endif
    FrontendArena__destroy(&arena);
}

/* Exercise the full nine-bit operation counts, not just 8-bit register windows. */
static void wide_structural_operation(void) {
    Bytecode code[516];
    unsigned n = 0;
    for(unsigned i = 0; i < 256; ++i) code[n++] = (Bytecode)OP(LOAD_NONE, 0);
    code[n++] = (Bytecode)OP(BUILD_TUPLE, 256);
    code[n++] = (Bytecode)OP(UNPACK_SEQUENCE, 256);
    for(unsigned i = 0; i < 256; ++i) code[n++] = (Bytecode)OP(POP_TOP, 0);
    code[n++] = (Bytecode)OP(RETURN_VALUE, BC_RETURN_VIRTUAL);
    CodeObject co = {0};
    co.source_words = (c11_vector){code, (int)n, (int)n, sizeof(Bytecode)};
    FrontendArena arena = {0};
    PyHirCfg cfg; PyHirSsa s; PyHirCfgError error;
    assert(PyHirCfg__build(&cfg, &arena, &co, 0, &error));
    assert(PyHirSsa__build_structural(&s, &arena, &cfg));
    assert(s.ops[256].operand_count == 256 && s.ops[257].result_count == 256);
    assert(PyHirSsa__verify(&s));
    FrontendArena__destroy(&arena);
}

static void deep_structural_cursor(void) {
#if TINYPY_HIR_DIRECT_MAX_OPS >= 4096
    const int depth=2048, n=2*depth;
    Bytecode* code=malloc((size_t)n*sizeof(*code)); assert(code);
    for(int i=0;i<depth;++i) code[i]=(Bytecode)OP(LOAD_FAST,0);
    for(int i=depth;i<n-1;++i) code[i]=(Bytecode)OP(BINARY_ADD,0);
    code[n-1]=(Bytecode)OP(RETURN_VALUE,0);
    CodeObject co={0}; co.nlocals=1;
    co.source_words=(c11_vector){code,n,n,sizeof(*code)};
    FrontendArena arena={0}; PyHirCfg cfg; PyHirCfgError error; PyHirSsa s;
    assert(PyHirCfg__build(&cfg,&arena,&co,1,&error));
    assert(cfg.max_stack==depth && cfg.max_canonical_stack==0);
    assert(PyHirSsa__build_structural(&s,&arena,&cfg));
    assert(PyHirSsa__verify(&s) && !PyHirSsa__analyze(&s,&arena));
    assert(s.ops[depth].operand_count==2);
    assert(s.operands[s.ops[depth].operand_base]==s.ops[depth-2].result_base);
    FrontendArena__destroy(&arena); free(code);
#endif
}

/* Exercise source and value IDs beyond uint16_t, plus a resume operand
 * vector larger than the old independent 65536-entry control limit. */
static void large_structural_graph(void) {
#if TINYPY_HIR_DIRECT_MAX_OPS >= 200000
    const int repetitions = 24000;
    const Bytecode sequence[] = {OP(LOAD_FAST,0), OP(LOAD_SMALL_INT,1),
                                 OP(BINARY_ADD,0), OP(STORE_FAST,0)};
    const int n = repetitions*(int)COUNT(sequence)+2;
    Bytecode* code = malloc((size_t)n*sizeof(*code));
    assert(code);
    for(int i=0;i<repetitions;++i) memcpy(code+i*COUNT(sequence),sequence,sizeof(sequence));
    code[n-2]=(Bytecode)OP(LOAD_FAST,0);
    code[n-1]=(Bytecode)OP(RETURN_VALUE,0);
    CodeObject co={0}; co.nlocals=1;
    co.source_words=(c11_vector){code,n,n,sizeof(*code)};
    FrontendArena arena={0}; PyHirCfg cfg; PyHirCfgError error; PyHirSsa s;
    assert(PyHirCfg__build(&cfg,&arena,&co,1,&error));
    assert(PyHirSsa__build_structural(&s,&arena,&cfg));
    assert(!s.fact_meta && !s.locals && !s.control);
    assert(s.value_count>UINT16_MAX && s.operand_count>UINT16_MAX);
    assert(PyHirSsa__verify(&s));
    assert(!PyHirSsa__analyze(&s,&arena));
    s.operands[s.ops[n-1].operand_base]=0;
    assert(!PyHirSsa__verify(&s));
    FrontendArena__destroy(&arena); free(code);

    const int yields=23000;
    const Bytecode suspend[]={OP(LOAD_SMALL_INT,1), OP(LOAD_SMALL_INT,2), OP(LOAD_SMALL_INT,3),
                              OP(LOAD_SMALL_INT,4), OP(YIELD_VALUE,0), OP(YIELD_RESUME,0),
                              OP(BUILD_TUPLE,4), OP(STORE_FAST,0)};
    const int m=yields*(int)COUNT(suspend)+1;
    code=malloc((size_t)m*sizeof(*code)); assert(code);
    for(int i=0;i<yields;++i) memcpy(code+i*COUNT(suspend),suspend,sizeof(suspend));
    code[m-1]=(Bytecode)OP(RETURN_VALUE,BC_RETURN_VIRTUAL);
    co.source_words=(c11_vector){code,m,m,sizeof(*code)};
    assert(PyHirCfg__build(&cfg,&arena,&co,0,&error));
    assert(PyHirSsa__build_structural(&s,&arena,&cfg));
    assert(s.control && s.control->resume_operand_count==(uint32_t)yields*3u);
    assert(PyHirSsa__verify(&s));
    uint32_t last=s.control->resume_operand_count-1u;
    s.control->resume_operands[last]=0;
    assert(!PyHirSsa__verify(&s));
    FrontendArena__destroy(&arena); free(code);
#endif
}

static void parser_source_projection(void) {
    PyHirParser p;
    CodeObject co = {0};
    c11_vector__ctor(&co.source_words, sizeof(Bytecode));
    c11_vector__ctor(&co.source_locations, sizeof(BytecodeEx));
    PyHirParser__init(&p, true);
    assert(PyHirParser__emit(&p, OP_LOAD_FAST, 0, 7, 0) == 0);
    assert(PyHirParser__emit(&p, OP_LOAD_FAST, 1, BC_KEEPLINE, 0) == 1);
    assert(PyHirParser__emit(&p, OP_BINARY_ADD, 0, BC_KEEPLINE, 0) == 2);
    assert(PyHirParser__emit(&p, OP_RETURN_VALUE, 0, 7, 0) == 3);
    assert(PyHirParser__emit(&p, OP_RETURN_VALUE, BC_RETURN_VIRTUAL, 7, 0) == 4);
    assert(co.source_words.length == 0 && p.linear.active);
    assert(PyHirParser__project(&p, &co));
    assert(co.source_words.length == 5 && PyHirSource__count(&co) == 5 && co.source_packed);
    assert(PyHirSource__location(&co, 1).lineno == 7);
    co.nlocals = 2;
    FrontendArena arena = {0}; PyHirCfg cfg; PyHirCfgError error;
    assert(PyHirCfg__build(&cfg, &arena, &co, 3, &error));
    PyHirSsa seeded, rebuilt;
    assert(PyHirLinear__finish(&p.linear, &seeded, &arena, &cfg));
    assert(PyHirSsa__build_structural(&rebuilt, &arena, &cfg));
    assert(seeded.value_count == rebuilt.value_count);
    assert(seeded.operand_count == rebuilt.operand_count);
    assert(!memcmp(seeded.operands, rebuilt.operands, seeded.operand_count * sizeof(PyHirValueId)));
    assert(PyHirSsa__analyze(&seeded, &arena));
    assert(PyHirSsa__verify(&seeded));
    FrontendArena__destroy(&arena);
    PyHirParser__destroy(&p);
    c11_vector__clear(&co.source_words); c11_vector__clear(&co.source_locations);

    PyHirParser__init(&p, true);
    PyHirParser__emit(&p, OP_LOAD_TRUE, 0, 1, 0);
    int jump = PyHirParser__emit(&p, OP_POP_JUMP_IF_FALSE, 0, 1, 0);
    PyHirParser__emit(&p, OP_JUMP_FORWARD, 0, 2, 0);
    PyHirParser__patch(&p, 2, 0);
    PyHirParser__patch(&p, jump, 3);
    PyHirParser__emit(&p, OP_RETURN_VALUE, BC_RETURN_VIRTUAL, 3, 0);
    assert(!p.linear.active);
    assert(PyHirParser__project(&p, &co));
    assert((int16_t)PyHirSource__word(&co, 1).arg == 2);
    assert((int16_t)PyHirSource__word(&co, 2).arg == -2);
    PyHirSourceOp decoded;
    assert(PyHirSource__get(&co, 2, &decoded));
    assert(decoded.target == 0 && decoded.line == 2 && decoded.immediate == 0);
    Bytecode encoded;
    BytecodeEx location;
    assert(PyHirSource__encode(&decoded, 2, 4, &encoded, &location));
    assert(encoded.op == OP_JUMP_FORWARD && (int16_t)encoded.arg == -2);
    assert(!PyHirSource__get(&co, -1, &decoded));
    assert(!PyHirSource__decode(&decoded, (Bytecode){OP_JUMP_FORWARD, 32767},
                                location, 2, 4));
    assert(!PyHirSource__decode(&decoded, (Bytecode){UINT16_MAX, 0}, location, 2, 4));
    FrontendArena graph_arena = {0};
    assert(PyHirCfg__build_source(&cfg, &graph_arena, &co, 3, p.ops.data, p.ops.length, &error));
    assert(cfg.block_count > 1);
    assert(PyHirSsa__build_source(&seeded, &graph_arena, &cfg, p.ops.data, p.ops.length));
    assert(PyHirSsa__build_structural(&rebuilt, &graph_arena, &cfg));
    assert(seeded.value_count == rebuilt.value_count && seeded.operand_count == rebuilt.operand_count);
    assert(!memcmp(seeded.operands, rebuilt.operands, seeded.operand_count * sizeof(PyHirValueId)));
    assert(PyHirSsa__analyze(&seeded, &graph_arena) && PyHirSsa__verify(&seeded));
    /* Even an unreachable mismatch must invalidate a parser seed. */
    PyHirSourceOp* source = p.ops.data;
    source[3].line++;
    assert(!PyHirSsa__build_source(&seeded, &graph_arena, &cfg, source, p.ops.length));
    assert(!PyHirCfg__build_source(&cfg, &graph_arena, &co, 3, source, p.ops.length, &error));
    FrontendArena__destroy(&graph_arena);
    PyHirParser__destroy(&p);
    c11_vector__clear(&co.source_words); c11_vector__clear(&co.source_locations);

    PyHirParser__init(&p, false);
    PyHirParser__emit(&p, OP_JUMP_FORWARD, 0, 1, 0);
    for(int i = 0; i < 32768; ++i) PyHirParser__emit(&p, OP_NO_OP, 0, 1, 0);
    PyHirParser__patch(&p, 0, 32768);
    assert(!PyHirParser__project(&p, &co));
    assert(co.source_words.length == 0 && co.source_locations.length == 0);
    PyHirParser__destroy(&p);
    c11_vector__dtor(&co.source_words); c11_vector__dtor(&co.source_locations);
}

static bool read_large_source(const void* context, int32_t ip, PyHirSourceOp* out) {
    const int32_t n = *(const int32_t*)context;
    *out = (PyHirSourceOp){OP_NO_OP, 0, -1, 100000, 90000};
    if(ip == 65535) *out = (PyHirSourceOp){OP_JUMP_FORWARD, 0, 65537, 100000, 90000};
    if(ip == 65537) *out = (PyHirSourceOp){OP_JUMP_FORWARD, 0, 65535, 100000, 90000};
    if(ip == n-1) *out = (PyHirSourceOp){OP_LOAD_SMALL_INT, UINT16_MAX, -1, 100001, 90001};
    return true;
}

static bool read_dense_source(const void* context, int32_t ip, PyHirSourceOp* out) {
    (void)context;
    *out = (PyHirSourceOp){OP_LOAD_SMALL_INT, (uint16_t)ip, -1, ip+1, ip};
    return true;
}

static bool read_bad_source(const void* context, int32_t ip, PyHirSourceOp* out) {
    (void)context;
    *out = (PyHirSourceOp){OP_JUMP_FORWARD, 0, ip+100, 1, 0};
    return true;
}

static void packed_source_storage(void) {
    CodeObject co = {0};
    const int32_t n = 65539;
    assert(PyHirSource__publish(&co, n, read_large_source, &n));
    assert(co.source_packed && PyHirSource__count(&co) == n);
    assert(co.source_words.capacity == n && co.source_locations.length == 2);
    assert(co.source_locations.elem_size == sizeof(PyHirLocationRun));
    assert((c11__getitem(uint32_t, &co.source_words, 65535) >> 8) == 65537u);
    assert((c11__getitem(uint32_t, &co.source_words, 65537) >> 8) == 65535u);
    assert((int16_t)PyHirSource__word(&co, 65535).arg == 2);
    assert((int16_t)PyHirSource__word(&co, 65537).arg == -2);
    assert(PyHirSource__word(&co, n-1).arg == UINT16_MAX);
    assert(PyHirSource__location(&co, n-2).iblock == 90000);
    assert(PyHirSource__location(&co, n-1).lineno == 100001);
    assert(!PyHirSource__same_location(&co, n-2, n-1));
    PyHirFlow flow;
    assert(PyHirCfg__flow_at(&co, 65535, &flow) && flow.target == 65537);
    assert(PyHirCfg__flow_at(&co, 65537, &flow) && flow.target == 65535);
    c11_vector__dtor(&co.source_words);
    c11_vector__dtor(&co.source_locations);
    assert(PyHirSource__publish(&co, 16, read_dense_source, NULL));
    assert(co.source_locations.elem_size == sizeof(BytecodeEx));
    assert(co.source_locations.length == 16 && co.source_locations.capacity == 16);
    for(int32_t i = 0; i < 16; ++i) {
        assert(PyHirSource__location(&co, i).lineno == i+1);
        assert(PyHirSource__location(&co, i).iblock == i);
    }
    c11_vector__dtor(&co.source_words);
    c11_vector__dtor(&co.source_locations);
    assert(!PyHirSource__publish(&co, 16, read_bad_source, NULL));
    assert(!co.source_words.data && !co.source_locations.data);
    assert(!PyHirSource__publish(&co, INT32_C(0x1000001), read_dense_source, NULL));
}

static void dominance_oracle(const PyHirDominance* d) {
    assert(d->node_count<128);
    for(uint32_t a=1;a<d->node_count;++a) {
        bool seen[128]={0}; uint32_t work[128]; unsigned count=0;
        if(a!=1) { seen[1]=true; work[count++]=1; }
        while(count) {
            uint32_t v=work[--count];
            for(uint32_t e=d->offsets[v];e<d->offsets[v+1];++e) {
                uint32_t target=d->arcs[e].target;
                if(target!=a && !seen[target]) { seen[target]=true; work[count++]=target; }
            }
        }
        for(uint32_t b=1;b<d->node_count;++b)
            assert(PyHirDom__dominates(d,a,b)==(d->idom[b]!=0 && !seen[b]));
    }
}

static void exceptional_dominance(void) {
    Bytecode code[]={OP(LOAD_SMALL_INT,7),OP(BEGIN_TRY,0),OP(LOAD_FAST,0),
        OP(POP_TOP,0),OP(END_TRY,0),OP(JUMP_FORWARD,4),OP(HANDLE_EXCEPTION,0),
        OP(END_TRY,0),OP(JUMP_FORWARD,1),OP(RETURN_VALUE,0)};
    BytecodeEx loc[COUNT(code)]={0};
    CodeBlock handler={CodeBlockType_TRY,-1,1,6,-1};
    CodeObject co={0}; co.nlocals=2;
    co.source_words=(c11_vector){code,COUNT(code),COUNT(code),sizeof(Bytecode)};
    co.source_locations=(c11_vector){loc,COUNT(loc),COUNT(loc),sizeof(*loc)};
    co.blocks=(c11_vector){&handler,1,1,sizeof(handler)};
    FrontendArena arena={0}; PyHirCfg cfg; PyHirSsa s; PyHirCfgError error; PyHirDominance d;
    assert(PyHirCfg__build(&cfg,&arena,&co,3,&error));
    assert(PyHirSsa__build(&s,&arena,&cfg));
    assert(PyHirDom__build(&d,&arena,&s) && PyHirDom__verify(&d,&s));
    dominance_oracle(&d);
    assert(PyHirDom__verify_values(&d,&s));
    assert(PyHirDom__dominates(&d,PyHirDom__completed(0),PyHirDom__before(6)));
    assert(!PyHirDom__dominates(&d,PyHirDom__completed(2),PyHirDom__before(6)));
    bool edge=false;
    for(uint32_t e=d.offsets[PyHirDom__before(2)];e<d.offsets[PyHirDom__before(2)+1];++e)
        edge|=d.arcs[e].kind==PY_HIR_ARC_EXCEPTION && d.arcs[e].target==PyHirDom__before(6);
    assert(edge);
    uint32_t from=PyHirDom__before(2);
    for(uint32_t e=d.offsets[from];e<d.offsets[from+1];++e) {
        if(d.arcs[e].kind!=PY_HIR_ARC_EXCEPTION) continue;
        d.arcs[e].kind=PY_HIR_ARC_NORMAL;
        assert(!PyHirDom__verify_values(&d,&s));
        d.arcs[e].kind=PY_HIR_ARC_EXCEPTION;
        break;
    }
    assert(PyHirDom__verify_values(&d,&s));
    PyHirStateValue v;
    assert(PyHirControl__edge_value(s.control,&s,2,false,2,&v));
    assert(v.kind==PY_HIR_STATE_CANONICAL && v.canonical_origin==s.ops[0].result_base && v.target_ip==6);
    assert(v.target_operand!=v.canonical_origin);
#if TINYPY_HIR_SPECIAL_SCCP && TINYPY_HIR_OPTIMIZE
    PyHirFact incoming=PyHirSsa__fact(&s,v.target_operand);
    assert(incoming.defined && !incoming.exact && !incoming.integer_known);
#endif
#if TINYPY_HIR_LOCAL_SSA
    for(int32_t b=0;b<cfg.block_count;++b) {
        for(unsigned e=0;e<cfg.blocks[b].successor_count;++e) {
            if(cfg.blocks[b].successors[e].kind!=PY_HIR_EDGE_HANDLER_ENTRY) continue;
            uint32_t version=s.locals->arguments[s.locals->blocks[b].argument_base[e]];
            assert(PyHirLocals__definition(s.locals,version)->kind==PY_HIR_LOCAL_OPAQUE);
        }
    }
#endif
    PyHirPayloadInputs inputs;
    assert(PyHirControl__payload_inputs(s.control,&s,6,&inputs));
    assert(PyHirControl__edge_value(s.control,&s,2,false,3,&v));
    assert(v.kind==PY_HIR_STATE_EXCEPTION && v.target_payload==inputs.exception);
    assert(PyHirObserve__at(&s,2).read_slot==0);
    assert(PyHirObserve__at(&s,2).flags&PY_HIR_OBSERVE_EXCEPTION);
    d.idom[PyHirDom__before(6)]=PyHirDom__completed(2);
    assert(!PyHirDom__verify(&d,&s));
    FrontendArena__destroy(&arena);
}

static void resumption_dominance(void) {
    Bytecode code[]={OP(LOAD_SMALL_INT,1),OP(LOAD_NONE,0),OP(YIELD_VALUE,0),
        OP(LOAD_FAST,0),OP(POP_TOP,0),OP(RETURN_VALUE,0)};
    FrontendArena arena={0}; CodeObject co; PyHirCfg cfg; PyHirSsa s; PyHirDominance d;
    build(&arena,&co,code,COUNT(code),&cfg,&s);
    assert(PyHirDom__build(&d,&arena,&s) && PyHirDom__verify(&d,&s));
    dominance_oracle(&d);
    assert(PyHirDom__verify_values(&d,&s));
    assert(!d.idom[PyHirDom__completed(2)]);
    assert(PyHirDom__dominates(&d,PyHirDom__before(2),PyHirDom__before(3)));
    PyHirStateValue v;
    assert(PyHirControl__edge_value(s.control,&s,2,true,0,&v));
#if TINYPY_HIR_LOCAL_SSA
    assert(s.locals && v.target_local && v.target_local==s.locals->ops[3].before);
    assert(PyHirLocals__definition(s.locals,v.target_local)->kind==PY_HIR_LOCAL_OPAQUE);
#endif
    assert(PyHirObserve__at(&s,2).flags&PY_HIR_OBSERVE_SUSPEND);
    FrontendArena__destroy(&arena);
}

static void payload_bindings(void) {
    Bytecode code[]={OP(LOAD_NONE,0),OP(YIELD_VALUE,0),OP(YIELD_RESUME,0),OP(RETURN_VALUE,0)};
    FrontendArena arena={0}; CodeObject co; PyHirCfg cfg; PyHirSsa s;
    build(&arena,&co,code,COUNT(code),&cfg,&s);
    PyHirStateValue sent, throwing; PyHirPayloadInputs inputs;
    assert(PyHirControl__edge_value(s.control,&s,1,true,2,&sent));
    assert(PyHirControl__edge_value(s.control,&s,1,true,3,&throwing));
    assert(PyHirControl__payload_inputs(s.control,&s,2,&inputs));
    assert(sent.target_payload==inputs.sent && sent.kind==PY_HIR_STATE_SENT);
    assert(throwing.kind==PY_HIR_STATE_THROWING && throwing.target_payload!=sent.target_payload);
    PyHirControl* c=(PyHirControl*)s.control; ++c->payload_base;
    assert(!PyHirSsa__verify(&s));
    FrontendArena__destroy(&arena);
}

#if TINYPY_HIR_SPECIAL_SCCP && TINYPY_HIR_OPTIMIZE
static void special_sccp(void) {
    /* The retained literal crosses a suspension. Saved operands keep their
     * SSA identity (the suspended frame cannot change them), so its exact
     * value survives; the sent value is still dynamic. */
    Bytecode code[]={OP(LOAD_SMALL_INT,7),OP(LOAD_NONE,0),OP(YIELD_VALUE,0),
        OP(UNARY_NOT,0),OP(POP_TOP,0),OP(LOAD_FALSE,0),OP(UNARY_NOT,0),OP(RETURN_VALUE,0)};
    BytecodeEx loc[COUNT(code)]={0};
    FrontendArena arena={0}; CodeObject co={0}; PyHirCfg cfg; PyHirSsa s; PyHirCfgError error;
    co.source_words=(c11_vector){code,COUNT(code),COUNT(code),sizeof(Bytecode)};
    co.source_locations=(c11_vector){loc,COUNT(loc),COUNT(loc),sizeof(*loc)};
    assert(PyHirCfg__build(&cfg,&arena,&co,0,&error) && PyHirSsa__build(&s,&arena,&cfg));
    assert(s.opaque_control && s.control && s.control->resume_operand_count==1);
    PyHirFact saved=PyHirSsa__fact(&s,s.ops[0].result_base);
    assert(saved.defined && saved.exact && saved.type==tp_int && saved.integer_known && saved.integer==7);
    /* not 7 on the resumed operand is now a constant. */
    assert(s.ops[3].folded_truth==PY_HIR_TRUTH_FALSE && s.ops[6].folded_truth==PY_HIR_TRUTH_TRUE);
    PyHirRewrite plan[COUNT(code)]; uint8_t live[COUNT(code)+1], params[COUNT(code)+1];
    assert(PyHirOpt__plan(&s,&arena,plan,live,params));
    /* The saved literal stays live across the suspension (DCE root), while
     * the now-pure, discarded `not 7` is removed. */
    assert(plan[0].kind==PY_HIR_KEEP && plan[3].kind==PY_HIR_DROP_VALUE);
    assert(plan[5].kind==PY_HIR_DROP_VALUE && plan[6].kind==PY_HIR_FOLD_BOOL);
    FrontendArena__destroy(&arena);
}
#endif

static void diamond_dominance(void) {
    Bytecode code[]={OP(LOAD_FAST,0),OP(POP_JUMP_IF_FALSE,3),OP(LOAD_SMALL_INT,7),
        OP(JUMP_FORWARD,2),OP(LOAD_SMALL_INT,8),OP(RETURN_VALUE,0)};
    FrontendArena arena={0}; CodeObject co; PyHirCfg cfg; PyHirSsa s; PyHirDominance d;
    build(&arena,&co,code,COUNT(code),&cfg,&s);
    assert(PyHirDom__build(&d,&arena,&s)); dominance_oracle(&d);
    assert(PyHirDom__verify_values(&d,&s));
    uint32_t use=PyHirDom__before(5), order=d.preorder[use];
    d.preorder[use]=0;
    assert(!PyHirDom__verify_values(&d,&s));
    d.preorder[use]=order;
    assert(PyHirDom__dominates(&d,PyHirDom__completed(1),PyHirDom__before(5)));
    assert(!PyHirDom__dominates(&d,PyHirDom__completed(2),PyHirDom__before(5)));
    assert(!PyHirDom__dominates(&d,PyHirDom__completed(4),PyHirDom__before(5)));
    FrontendArena__destroy(&arena);
}

static void frame_observability(void) {
    Bytecode code[]={OP(LOAD_SMALL_INT,1),OP(STORE_FAST,0),OP(LOAD_SMALL_INT,2),
        OP(STORE_FAST,0),OP(LOAD_FAST,0),OP(RETURN_VALUE,0)};
    BytecodeEx loc[COUNT(code)]={0};
    FrontendArena arena={0}; CodeObject co={0}; co.nlocals=2;
    co.source_words=(c11_vector){code,COUNT(code),COUNT(code),sizeof(Bytecode)};
    co.source_locations=(c11_vector){loc,COUNT(loc),COUNT(loc),sizeof(*loc)};
    PyHirCfg cfg; PyHirCfgError error; PyHirSsa s; PyHirDominance d; PyHirFrameLiveness l;
    assert(PyHirCfg__build(&cfg,&arena,&co,0,&error) && PyHirSsa__build(&s,&arena,&cfg));
    assert(PyHirDom__build(&d,&arena,&s) && PyHirFrameLiveness__build(&l,&arena,&s,&d));
#if !TINYPY_ENABLE_WATCHDOG
    assert(!(l.live[PyHirDom__completed(1)]&1u));
#endif
    assert(l.live[PyHirDom__completed(3)]&1u);
    assert(l.live[PyHirDom__before(4)]==3u); /* traceback may inspect both locals */
    FrontendArena__reset(&arena);
    loc[2].lineno=loc[3].lineno=loc[4].lineno=loc[5].lineno=2;
    assert(PyHirCfg__build(&cfg,&arena,&co,0,&error) && PyHirSsa__build(&s,&arena,&cfg));
    assert(PyHirDom__build(&d,&arena,&s) && PyHirFrameLiveness__build(&l,&arena,&s,&d));
    assert(l.live[PyHirDom__completed(1)]&1u); /* trace sees first store */
    FrontendArena__destroy(&arena);
}

static void random_dominance(void) {
    enum { BLOCKS=20, OPS=2*BLOCKS+1 };
    Bytecode code[OPS]; uint32_t rng=UINT32_C(0x31a7ef29);
    FrontendArena arena={0};
    for(unsigned iteration=0;iteration<256;++iteration) {
        for(int b=0;b<BLOCKS;++b) {
            rng^=rng<<13; rng^=rng>>17; rng^=rng<<5;
            int target=(int)(rng%(BLOCKS+1))*2;
            code[2*b]=(Bytecode)OP(LOAD_FAST,0);
            code[2*b+1]=(Bytecode)OP(POP_JUMP_IF_FALSE,target-(2*b+1));
        }
        code[OPS-1]=(Bytecode)OP(RETURN_VALUE,BC_RETURN_VIRTUAL);
        CodeObject co; PyHirCfg cfg; PyHirSsa s; PyHirDominance d;
        build(&arena,&co,code,OPS,&cfg,&s);
        assert(PyHirDom__build(&d,&arena,&s));
        dominance_oracle(&d);
        assert(PyHirDom__verify_values(&d,&s));
        FrontendArena__reset(&arena);
    }
    FrontendArena__destroy(&arena);
}

int main(void) {
    diamond_dominance(); exceptional_dominance(); resumption_dominance(); frame_observability(); random_dominance(); payload_bindings();
#if TINYPY_HIR_SPECIAL_SCCP && TINYPY_HIR_OPTIMIZE
    special_sccp();
#endif
    split_fact_storage(); wide_structural_operation(); deep_structural_cursor(); large_structural_graph(); packed_source_storage(); parser_source_projection(); diamond(); structural_graph(); chained_comparison(); loop(); shuffles_and_effects(); dead_branch(); suspension(); saved_operands();
#if TINYPY_HIR_OPTIMIZE
    sccp_pruned_merge(); sccp_loop_widening(); sccp_short_circuit(); dse_source_boundaries();
#endif
#if TINYPY_HIR_LOCAL_SSA && TINYPY_HIR_OPTIMIZE
    local_versions(); local_edge_versions();
#endif
#if TINYPY_HIR_GLOBAL_EA && TINYPY_HIR_OPTIMIZE
    global_escape();
#endif
#if TINYPY_HIR_GVN && TINYPY_HIR_OPTIMIZE && !TINYPY_ENABLE_WATCHDOG
    common_expression();
#endif
    FrontendArena__trim_cache(); puts("HIR SSA smoke tests: ok"); return 0;
}
