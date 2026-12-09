#include "tinypy/jit/reg_frontend.h"
#include "tinypy/jit/backend.h"
#include "tinypy/jit/optimizer.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Unlike assert(), CHECK always evaluates its argument, including in release builds. */
#define CHECK(expr)                                                                  \
    do {                                                                             \
        if(!(expr)) {                                                                \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #expr); \
            exit(1);                                                                 \
        }                                                                            \
    } while(0)

static void code_init(RegCode* code, uint16_t nregs) {
    memset(code, 0, sizeof(*code));
    c11_vector__ctor(&code->code, sizeof(RegBytecode));
    c11_vector__ctor(&code->source_ip, sizeof(int32_t));
    code->nregs = nregs;
}

static void code_add(RegCode* code, RegBytecode ins) {
    c11_vector__push(RegBytecode, &code->code, ins);
    c11_vector__push(int32_t, &code->source_ip, code->code.length - 1);
}

static void code_destroy(RegCode* code) {
    c11_vector__dtor(&code->code);
    c11_vector__dtor(&code->source_ip);
}

static JitRegion lower(RegCode* code, JitRegFrontendStats* stats) {
    JitRegion region;
    JitRegLowerError error;
    bool ok = jit_lower_regcode_to_mir(code, NULL, NULL, &region, stats, &error);
    if(!ok) fprintf(stderr, "MIR lowering failed at %d: %s\n", error.reg_pc, error.message);
    CHECK(ok);
    char reason[256];
    CHECK(jit_region_verify(&region, reason, sizeof(reason)));
    for(int bi = 0; bi < region.blocks.length; bi++) {
        const JitBlock* block = c11__at(JitBlock, &region.blocks, bi);
        for(int i = 0; i < block->insts.length; i++) {
            const JitInst* inst = jit_region_inst_const(&region,
                c11__getitem(JitInstId, &block->insts, i));
            if(inst->op == JIT_OP_PHI) {
                CHECK(inst->operands.count == (uint32_t)block->predecessors.length);
            }
        }
    }
    JitOptimizer optimizer;
    jit_optimizer_init(&optimizer);
    jit_optimizer_add_default_pipeline(&optimizer);
    optimizer.verify_after_each_pass = true;
    bool optimized = jit_optimizer_run(&optimizer, &region, reason, sizeof(reason));
    if(!optimized) fprintf(stderr, "optimizer rejected MIR: %s\n", reason);
    CHECK(optimized);
    jit_optimizer_destroy(&optimizer);
    return region;
}

static unsigned round_test_calls;
static bool round_test_changed;

static bool round_test_pass(JitRegion* region) {
    (void)region;
    round_test_calls++;
    return round_test_changed;
}

static void test_optimizer_round_limit(void) {
    JitRegion region;
    jit_region_init(&region, JIT_REGION_FUNCTION, NULL, 0, -1);
    JitBlockId entry = jit_region_add_block(&region, 1, JIT_BLOCK_ENTRY);
    JitBuilder builder;
    jit_builder_init(&builder, &region, entry);
    JitValueId result = jit_builder_const_i64(&builder, 1);
    jit_builder_return(&builder, result);
    JitOptimizer optimizer;
    jit_optimizer_init(&optimizer);
    jit_optimizer_add(&optimizer, "count-rounds", round_test_pass);
    char reason[256];
    round_test_calls = 0;
    round_test_changed = true;
    CHECK(jit_optimizer_run(&optimizer, &region, reason, sizeof(reason)));
    CHECK(round_test_calls == 2);
    round_test_calls = 0;
    round_test_changed = false;
    CHECK(jit_optimizer_run(&optimizer, &region, reason, sizeof(reason)));
    CHECK(round_test_calls == 1);
    jit_optimizer_destroy(&optimizer);
    jit_region_destroy(&region);
}

static void test_simple(void) {
    RegCode code;
    code_init(&code, 3);
    code_add(&code, RBC_ASBX(RBC_LOAD_I16, 0, 37));
    code_add(&code, RBC_ASBX(RBC_LOAD_I16, 1, 5));
    code_add(&code, RBC_ABC(RBC_ADD_INT, 2, 0, 1));
    code_add(&code, RBC_ABC(RBC_RETURN, 2, 0, 0));
    JitRegFrontendStats stats;
    JitRegion region = lower(&code, &stats);
    CHECK(stats.reachable_blocks == 1);
    CHECK(stats.phi_count == 3);
    CHECK(stats.side_exits == 0);
    jit_region_destroy(&region);
    code_destroy(&code);
}

static void test_loop_fused(void) {
    RegCode code;
    code_init(&code, 1);
    code_add(&code, RBC_ASBX(RBC_LOAD_I16, 0, 0));
    code_add(&code, RBC_ABC(RBC_CMP_I8_BRANCH, 0, 10, REG_CMP_LT | REG_CMP_BRANCH_TRUE));
    code_add(&code, RBC_ASBX(RBC_SUPER_DATA, 0, 2));
    code_add(&code, RBC_ABC(RBC_RETURN, 0, 0, 0));
    code_add(&code, RBC_ABC(RBC_ADD_I8, 0, 0, 1));
    code_add(&code, RBC_ASBX(RBC_JUMP, 0, -4));
    JitRegFrontendStats stats;
    JitRegion region = lower(&code, &stats);
    CHECK(stats.backedges == 1);
    CHECK(stats.poll_count == 1);
    CHECK(stats.reachable_blocks >= 4);
    CHECK(stats.side_exits == 0);
    bool seen_phi_with_loop = false;
    for(int bi=0;bi<region.blocks.length;bi++) {
        const JitBlock* b = c11__at(JitBlock, &region.blocks, bi);
        if(!(b->flags & JIT_BLOCK_LOOP_HEADER)) continue;
        for(int i=0;i<b->insts.length;i++) {
            const JitInst* inst=jit_region_inst_const(&region,c11__getitem(JitInstId,&b->insts,i));
            if(inst->op==JIT_OP_PHI && inst->operands.count==2) seen_phi_with_loop=true;
        }
    }
    CHECK(seen_phi_with_loop);
    jit_region_destroy(&region);
    code_destroy(&code);
}

static void test_diamond(void) {
    RegCode code;
    code_init(&code, 2);
    code_add(&code, RBC_ABC(RBC_LOAD_BOOL, 0, 1, 0));
    code_add(&code, RBC_ASBX(RBC_JUMP_IF_FALSE, 0, 3));
    code_add(&code, RBC_ASBX(RBC_LOAD_I16, 1, 7));
    code_add(&code, RBC_ASBX(RBC_JUMP, 0, 2));
    code_add(&code, RBC_ASBX(RBC_LOAD_I16, 1, 9));
    code_add(&code, RBC_ABC(RBC_RETURN, 1, 0, 0));
    JitRegFrontendStats stats;
    JitRegion region = lower(&code, &stats);
    CHECK(stats.reachable_blocks >= 4);
    jit_region_destroy(&region);
    code_destroy(&code);
}

static void test_fused_register_compare(void) {
    RegCode code;
    code_init(&code, 2);
    code_add(&code, RBC_ASBX(RBC_LOAD_I16, 0, 4));
    code_add(&code, RBC_ASBX(RBC_LOAD_I16, 1, 4));
    code_add(&code, RBC_ABC(RBC_CMP_BRANCH, 0, 1, REG_CMP_EQ | REG_CMP_BRANCH_TRUE));
    code_add(&code, RBC_ASBX(RBC_SUPER_DATA, 0, 2));
    code_add(&code, RBC_ABC(RBC_RETURN, 0, 0, 0));
    code_add(&code, RBC_ABC(RBC_RETURN, 1, 0, 0));
    JitRegFrontendStats stats;
    JitRegion region = lower(&code, &stats);
    CHECK(stats.side_exits == 0);
    CHECK(stats.reachable_blocks >= 3);
    jit_region_destroy(&region);
    code_destroy(&code);
}

static void test_const_pool(void) {
    RegCode code;
    code_init(&code, 1);
    code_add(&code, RBC_ABX(RBC_LOAD_CONST, 0, 0));
    code_add(&code, RBC_ABC(RBC_RETURN, 0, 0, 0));
    JitRegion region;
    JitRegLowerError error;
    CHECK(!jit_lower_regcode_to_mir(&code, NULL, NULL, &region, NULL, &error));
    CHECK(error.status == JIT_REG_LOWER_INVALID_BYTECODE);
    CodeObject source;
    memset(&source, 0, sizeof(source));
    c11_vector__ctor(&source.consts, sizeof(py_TValue));
    c11_vector__ctor(&source.codes_ex, sizeof(BytecodeEx));
    py_TValue value;
    memset(&value, 0, sizeof(value));
    c11_vector__push(py_TValue, &source.consts, value);
    JitRegFrontendStats stats;
    bool ok = jit_lower_regcode_to_mir(&code, &source, NULL, &region, &stats, &error);
    CHECK(ok);
    jit_region_destroy(&region);
    c11_vector__dtor(&source.consts);
    c11_vector__dtor(&source.codes_ex);
    code_destroy(&code);
}

static void test_unsupported_and_errors(void) {
    RegCode code;
    code_init(&code, 1);
    code_add(&code, RBC_ASBX(RBC_LOAD_I16, 0, 1));
    code_add(&code, RBC_ABC(RBC_CALL, 0, 0, 0));
    code_add(&code, RBC_ABC(RBC_RETURN, 0, 0, 0));
    JitRegFrontendStats stats;
    JitRegion region = lower(&code, &stats);
    CHECK(stats.side_exits == 1);
    CHECK(region.states.length >= 1);
    const JitState* state = c11__at(JitState, &region.states, 0);
    CHECK(state->bytecode_ip == 1);
    CHECK(state->locals.count == 1);
    jit_region_destroy(&region);
    code_destroy(&code);

    code_init(&code, 1);
    code_add(&code, RBC_ASBX(RBC_JUMP, 0, 2));
    code_add(&code, RBC_ABC(RBC_CMP_I8_BRANCH, 0, 3, REG_CMP_LT));
    code_add(&code, RBC_ASBX(RBC_SUPER_DATA, 0, 1));
    code_add(&code, RBC_ABC(RBC_RETURN_NONE, 0, 0, 0));
    JitRegLowerError err;
    CHECK(!jit_lower_regcode_to_mir(&code, NULL, NULL, &region, NULL, &err));
    CHECK(err.status == JIT_REG_LOWER_INVALID_BYTECODE);
    code_destroy(&code);
}


static void test_invalid_register(void) {
    RegCode code;
    code_init(&code, 2);
    code_add(&code, RBC_ABC(RBC_ADD, 9, 0, 1));
    code_add(&code, RBC_ABC(RBC_RETURN_NONE, 0, 0, 0));
    JitRegion region;
    JitRegLowerError err;
    CHECK(!jit_lower_regcode_to_mir(&code, NULL, NULL, &region, NULL, &err));
    CHECK(err.status == JIT_REG_LOWER_INVALID_BYTECODE);
    CHECK(err.reg_pc == 0);
    code_destroy(&code);
}

static void test_many_blocks(void) {
    RegCode code;
    code_init(&code, 8);
    for(int i = 0; i < 1024; i++) code_add(&code, RBC_ASBX(RBC_JUMP, 0, 1));
    code_add(&code, RBC_ABC(RBC_RETURN_NONE, 0, 0, 0));
    JitRegFrontendStats stats;
    JitRegion region = lower(&code, &stats);
    CHECK(stats.reachable_blocks == 1025);
    CHECK(stats.phi_count == 1025 * 8);
    jit_region_destroy(&region);
    code_destroy(&code);
}

static void test_mask_range(JitOpcode op, int64_t mask, int64_t bound, int expected) {
    JitRegion region;
    jit_region_init(&region, JIT_REGION_FUNCTION, NULL, 0, -1);
    JitBlockId entry = jit_region_add_block(&region, 1, JIT_BLOCK_ENTRY);
    JitBuilder builder;
    jit_builder_init(&builder, &region, entry);
    JitImmediate zero = {0};
    JitTypeInfo integer = jit_type_exact(JIT_TYPE_I64, JIT_KNOWN_INT);
    JitValueId input = jit_builder_emit_value(&builder, JIT_OP_GUARDED_REG, integer, NULL, 0, zero, 0);
    JitValueId limit = jit_builder_const_i64(&builder, mask);
    JitValueId and_args[] = {input, limit};
    JitValueId masked = jit_builder_emit_value(&builder, JIT_OP_AND_I64, integer, and_args, 2, zero, 0);
    JitValueId constant = jit_builder_const_i64(&builder, bound);
    JitValueId cmp_args[] = {masked, constant};
    JitValueId result = jit_builder_emit_value(&builder, op, jit_type_exact(JIT_TYPE_BOOL, JIT_KNOWN_BOOL),
                                               cmp_args, 2, zero, 0);
    jit_builder_return(&builder, result);
    CHECK(jit_opt_integer_ranges(&region) == (expected >= 0));
    const JitInst* comparison = jit_region_inst_const(&region, jit_region_value_const(&region, result)->def);
    if(expected >= 0) {
        CHECK(comparison->op == JIT_OP_CONST_BOOL);
        CHECK(comparison->imm.u32 == (uint32_t)expected);
    } else {
        CHECK(comparison->op == op);
    }
    jit_region_destroy(&region);
}

static void test_integer_optimizations(void) {
    test_mask_range(JIT_OP_LT_I64, 15, 16, 1);
    test_mask_range(JIT_OP_LE_I64, 15, -1, 0);
    test_mask_range(JIT_OP_GE_I64, 15, 0, 1);
    test_mask_range(JIT_OP_GT_I64, 15, 15, 0);
    test_mask_range(JIT_OP_EQ_I64, 10, 4, 0);
    test_mask_range(JIT_OP_NE_I64, 10, 4, 1);
    test_mask_range(JIT_OP_EQ_I64, 15, 4, -1);
    test_mask_range(JIT_OP_LT_I64, -1, 0, -1);

    JitRegion region;
    jit_region_init(&region, JIT_REGION_FUNCTION, NULL, 0, -1);
    JitBlockId entry = jit_region_add_block(&region, 1, JIT_BLOCK_ENTRY);
    JitBuilder builder;
    jit_builder_init(&builder, &region, entry);
    JitImmediate zero = {0};
    JitTypeInfo integer = jit_type_exact(JIT_TYPE_I64, JIT_KNOWN_INT);
    JitValueId input = jit_builder_emit_value(&builder, JIT_OP_GUARDED_REG, integer, NULL, 0, zero, 0);
    JitValueId one = jit_builder_const_i64(&builder, 1);
    JitValueId args[] = {input, one};
    JitValueId result = jit_builder_emit_value(&builder, JIT_OP_MOD_I64, integer, args, 2, zero, 0);
    jit_builder_return(&builder, result);
    CHECK(jit_opt_peephole(&region));
    const JitInst* reduced = jit_region_inst_const(&region, jit_region_value_const(&region, result)->def);
    CHECK(reduced->op == JIT_OP_SUB_I64);
    const JitValueId* reduced_args = jit_inst_operands(&region, reduced);
    CHECK(reduced_args[0] == input && reduced_args[1] == input);
    jit_region_destroy(&region);
}

static void test_redundant_guards(void) {
    JitRegion region;
    jit_region_init(&region, JIT_REGION_FUNCTION, NULL, 0, -1);
    JitBlockId entry = jit_region_add_block(&region, 1, JIT_BLOCK_ENTRY);
    JitBuilder builder;
    jit_builder_init(&builder, &region, entry);
    JitImmediate type = {.u32 = 1};
    JitTypeInfo integer = jit_type_exact(JIT_TYPE_I64, JIT_KNOWN_INT);
    JitValueId first = jit_builder_emit_value(&builder, JIT_OP_GUARDED_REG, integer, NULL, 0, type, 3);
    JitValueId duplicate = jit_builder_emit_value(&builder, JIT_OP_GUARDED_REG, integer, NULL, 0, type, 3);
    JitImmediate zero = {0};
    jit_builder_emit(&builder, JIT_OP_STORE_REG, jit_type_unknown(JIT_TYPE_VOID), &first, 1, zero, 3);
    JitValueId after_store = jit_builder_emit_value(&builder, JIT_OP_GUARDED_REG, integer, NULL, 0, type, 3);
    JitImmediate raw = {.u32 = 0x10000};
    JitValueId raw1 = jit_builder_emit_value(&builder, JIT_OP_GUARDED_REG, integer, NULL, 0, raw, 3);
    JitValueId raw2 = jit_builder_emit_value(&builder, JIT_OP_GUARDED_REG, integer, NULL, 0, raw, 3);
    JitValueId args[] = {duplicate, after_store, raw1, raw2};
    jit_builder_emit(&builder, JIT_OP_SAFEPOINT, jit_type_unknown(JIT_TYPE_VOID), args, 4, zero, 0);
    jit_builder_return(&builder, after_store);
    CHECK(jit_opt_redundant_guards(&region));
    CHECK(jit_region_inst_const(&region, jit_region_value_const(&region, duplicate)->def)->removed);
    CHECK(!jit_region_inst_const(&region, jit_region_value_const(&region, after_store)->def)->removed);
    CHECK(!jit_region_inst_const(&region, jit_region_value_const(&region, raw2)->def)->removed);
    const JitBlock* block = jit_region_block_const(&region, entry);
    const JitInst* keep = jit_region_inst_const(&region, c11__getitem(JitInstId, &block->insts, 6));
    CHECK(jit_inst_operands(&region, keep)[0] == first);
    jit_region_destroy(&region);
}

static void test_global_guards(int scenario) {
    JitRegion region;
    jit_region_init(&region, JIT_REGION_FUNCTION, NULL, 0, -1);
    JitBlockId entry = jit_region_add_block(&region, 1, JIT_BLOCK_ENTRY);
    JitBlockId middle = jit_region_add_block(&region, 1, 0);
    JitBlockId target = jit_region_add_block(&region, 1, 0);
    JitBlockId finish = jit_region_add_block(&region, 1, 0);
    JitBlockId side = scenario == 2 ? jit_region_add_block(&region, 1, JIT_BLOCK_ENTRY) : JIT_INVALID_BLOCK;
    JitBuilder builder;
    jit_builder_init(&builder, &region, entry);
    JitImmediate type = {.u32 = 1};
    JitImmediate zero = {0};
    JitTypeInfo integer = jit_type_exact(JIT_TYPE_I64, JIT_KNOWN_INT);
    JitValueId first = jit_builder_emit_value(&builder, JIT_OP_GUARDED_REG, integer, NULL, 0, type, 3);
    jit_builder_jump(&builder, middle);
    jit_builder_set_block(&builder, middle);
    if(scenario == 1)
        jit_builder_emit(&builder, JIT_OP_STORE_REG, jit_type_unknown(JIT_TYPE_VOID), &first, 1, zero, 3);
    jit_builder_jump(&builder, target);
    jit_builder_set_block(&builder, target);
    JitValueId duplicate = jit_builder_emit_value(&builder, JIT_OP_GUARDED_REG, integer, NULL, 0, type, 3);
    if(scenario == 3) {
        jit_builder_emit(&builder, JIT_OP_STORE_REG, jit_type_unknown(JIT_TYPE_VOID), &duplicate, 1, zero, 3);
        JitValueId condition = jit_builder_emit_value(&builder, JIT_OP_GUARDED_REG,
            jit_type_exact(JIT_TYPE_BOOL, JIT_KNOWN_BOOL), NULL, 0, type, 4);
        jit_builder_branch(&builder, condition, target, finish);
    } else {
        jit_builder_jump(&builder, finish);
    }
    jit_builder_set_block(&builder, finish);
    jit_builder_return(&builder, duplicate);
    if(side != JIT_INVALID_BLOCK) {
        jit_builder_set_block(&builder, side);
        jit_builder_jump(&builder, target);
    }
    jit_region_rebuild_cfg(&region);
    CHECK(jit_opt_redundant_guards(&region) == (scenario == 0));
    CHECK(jit_region_inst_const(&region, jit_region_value_const(&region, duplicate)->def)->removed ==
          (scenario == 0));
    const JitBlock* finish_block = jit_region_block_const(&region, finish);
    const JitInst* ret = jit_region_inst_const(&region, c11_vector__back(JitInstId, &finish_block->insts));
    CHECK(jit_inst_operands(&region, ret)[0] == (scenario == 0 ? first : duplicate));
    jit_region_destroy(&region);
}

static void test_global_gvn(bool side_entry) {
    JitRegion region;
    jit_region_init(&region, JIT_REGION_FUNCTION, NULL, 0, -1);
    JitBlockId entry = jit_region_add_block(&region, 1, JIT_BLOCK_ENTRY);
    JitBlockId left = jit_region_add_block(&region, 1, 0);
    JitBlockId right = jit_region_add_block(&region, 1, 0);
    JitBlockId side = side_entry ? jit_region_add_block(&region, 1, JIT_BLOCK_ENTRY) : JIT_INVALID_BLOCK;
    JitBuilder builder;
    jit_builder_init(&builder, &region, entry);
    JitImmediate zero = {0};
    JitValueId first = jit_builder_const_i64(&builder, 7);
    JitValueId cond = jit_builder_emit_value(&builder, JIT_OP_GUARDED_REG,
        jit_type_exact(JIT_TYPE_BOOL, JIT_KNOWN_BOOL), NULL, 0, zero, 1);
    jit_builder_branch(&builder, cond, left, right);
    jit_builder_set_block(&builder, left);
    JitValueId duplicate = jit_builder_const_i64(&builder, 7);
    jit_builder_return(&builder, duplicate);
    jit_builder_set_block(&builder, right);
    jit_builder_return(&builder, first);
    if(side_entry) {
        jit_builder_set_block(&builder, side);
        jit_builder_jump(&builder, left);
    }
    jit_region_rebuild_cfg(&region);
    bool changed = jit_opt_gvn(&region);
    CHECK(changed == !side_entry);
    CHECK(jit_region_inst_const(&region, jit_region_value_const(&region, duplicate)->def)->removed == !side_entry);
    jit_region_destroy(&region);
}

static bool block_has_inst(const JitBlock* block, JitInstId id) {
    c11__foreach(JitInstId, &block->insts, item) if(*item == id) return true;
    return false;
}

static void test_licm(bool side_entry) {
    JitRegion region;
    jit_region_init(&region, JIT_REGION_FUNCTION, NULL, 0, -1);
    JitBlockId entry = jit_region_add_block(&region, 1, JIT_BLOCK_ENTRY);
    JitBlockId header = jit_region_add_block(&region, 8, JIT_BLOCK_LOOP_HEADER);
    JitBlockId body = jit_region_add_block(&region, 8, 0);
    JitBlockId exit_block = jit_region_add_block(&region, 1, 0);
    JitBlockId side = side_entry ? jit_region_add_block(&region, 1, JIT_BLOCK_ENTRY) : JIT_INVALID_BLOCK;
    JitBuilder builder;
    jit_builder_init(&builder, &region, entry);
    JitImmediate zero = {0};
    JitTypeInfo integer = jit_type_exact(JIT_TYPE_I64, JIT_KNOWN_INT);
    JitValueId input = jit_builder_emit_value(&builder, JIT_OP_GUARDED_REG, integer, NULL, 0, zero, 0);
    JitValueId mask = jit_builder_const_i64(&builder, 7);
    jit_builder_jump(&builder, header);
    jit_builder_set_block(&builder, header);
    JitValueId cond = jit_builder_emit_value(&builder, JIT_OP_GUARDED_REG,
        jit_type_exact(JIT_TYPE_BOOL, JIT_KNOWN_BOOL), NULL, 0, zero, 1);
    jit_builder_branch(&builder, cond, body, exit_block);
    jit_builder_set_block(&builder, body);
    JitValueId operands[] = {input, mask};
    JitValueId invariant = side_entry ? jit_builder_const_i64(&builder, 9)
                                     : jit_builder_emit_value(&builder, JIT_OP_AND_I64, integer, operands, 2, zero, 0);
    JitInstId invariant_id = jit_region_value_const(&region, invariant)->def;
    JitValueId checked_args[] = {invariant, invariant};
    JitValueId checked = jit_builder_emit_value(&builder, JIT_OP_ADD_I64, integer, checked_args, 2, zero, 0);
    JitInstId checked_id = jit_region_value_const(&region, checked)->def;
    JitValueId changing = jit_builder_emit_value(&builder, JIT_OP_GUARDED_REG, integer, NULL, 0, zero, 2);
    JitValueId variant_args[] = {changing, invariant};
    JitValueId variant = jit_builder_emit_value(&builder, JIT_OP_AND_I64, integer, variant_args, 2, zero, 0);
    JitInstId variant_id = jit_region_value_const(&region, variant)->def;
    JitValueId keep[] = {invariant, checked, variant};
    jit_builder_emit(&builder, JIT_OP_SAFEPOINT, jit_type_unknown(JIT_TYPE_VOID), keep, 3, zero, 0);
    jit_builder_jump(&builder, header);
    jit_builder_set_block(&builder, exit_block);
    jit_builder_return(&builder, cond);
    if(side_entry) {
        jit_builder_set_block(&builder, side);
        jit_builder_jump(&builder, header);
    }
    jit_region_rebuild_cfg(&region);
    CHECK(jit_opt_licm(&region) == !side_entry);
    CHECK(block_has_inst(jit_region_block_const(&region, side_entry ? body : entry), invariant_id));
    CHECK(block_has_inst(jit_region_block_const(&region, body), checked_id));
    CHECK(block_has_inst(jit_region_block_const(&region, body), variant_id));
    char error[256];
    CHECK(jit_region_verify(&region, error, sizeof(error)));
    JitBackendOptions options;
    JitBackendError backend_error;
    JitLirFunction lir;
    jit_backend_options_init(&options);
    CHECK(jit_lower_mir_to_lir(&region, &options, &lir, NULL, &backend_error));
    jit_lir_destroy(&lir);
    jit_region_destroy(&region);
}

static void test_cfg_and_constants(bool side_entry, bool keep_state, bool fold_constants) {
    JitRegion region;
    jit_region_init(&region, JIT_REGION_FUNCTION, NULL, 0, -1);
    JitBlockId entry = jit_region_add_block(&region, 1, JIT_BLOCK_ENTRY);
    JitBlockId left = jit_region_add_block(&region, 1, 0);
    JitBlockId right = jit_region_add_block(&region, 1, side_entry ? JIT_BLOCK_ENTRY : 0);
    JitBlockId join = jit_region_add_block(&region, 1, 0);
    JitBuilder builder;
    jit_builder_init(&builder, &region, entry);
    JitValueId condition = jit_builder_const_bool(&builder, true);
    jit_builder_branch(&builder, condition, left, right);
    jit_builder_set_block(&builder, left);
    JitValueId a = jit_builder_const_i64(&builder, 7);
    jit_builder_jump(&builder, join);
    jit_builder_set_block(&builder, right);
    JitValueId b = jit_builder_const_i64(&builder, 9);
    JitInstId b_id = jit_region_value_const(&region, b)->def;
    jit_builder_jump(&builder, join);
    jit_builder_set_block(&builder, join);
    JitValueId incoming[] = {a, b};
    JitImmediate zero = {0};
    JitValueId result = jit_builder_emit_value(&builder, JIT_OP_PHI,
        jit_type_exact(JIT_TYPE_I64, JIT_KNOWN_INT), incoming, 2, zero, 0);
    jit_builder_return(&builder, result);
    if(keep_state) jit_region_add_state(&region, 42, &b, 1, NULL, 0);
    jit_region_rebuild_cfg(&region);
    if(fold_constants) {
        CHECK(jit_opt_conditional_constants(&region) == !side_entry);
        const JitInst* phi = jit_region_inst_const(&region, jit_region_value_const(&region, result)->def);
        CHECK(phi->op == (side_entry ? JIT_OP_PHI : JIT_OP_CONST_I64));
        if(!side_entry) CHECK(phi->imm.i64 == 7);
    } else {
        CHECK(jit_opt_branch_fold(&region));
        CHECK(jit_opt_cfg_cleanup(&region) == (!side_entry && !keep_state));
        const JitInst* phi = jit_region_inst_const(&region, jit_region_value_const(&region, result)->def);
        CHECK(phi->operands.count == (uint32_t)(!side_entry && !keep_state ? 1 : 2));
        CHECK(jit_region_inst_const(&region, b_id)->removed == (!side_entry && !keep_state));
    }
    char error[256];
    CHECK(jit_region_verify(&region, error, sizeof(error)));
    JitBackendOptions options;
    JitBackendError backend_error;
    JitLirFunction lir;
    jit_backend_options_init(&options);
    CHECK(jit_lower_mir_to_lir(&region, &options, &lir, NULL, &backend_error));
    jit_lir_destroy(&lir);
    jit_region_destroy(&region);
}

static void test_fold_removes_phi_edge(void) {
    JitRegion region;
    jit_region_init(&region, JIT_REGION_FUNCTION, NULL, 0, -1);
    JitBlockId entry = jit_region_add_block(&region, 1, JIT_BLOCK_ENTRY);
    JitBlockId other = jit_region_add_block(&region, 1, 0);
    JitBlockId join = jit_region_add_block(&region, 1, 0);
    JitBuilder builder;
    jit_builder_init(&builder, &region, entry);
    JitValueId first = jit_builder_const_i64(&builder, 7);
    JitValueId condition = jit_builder_const_bool(&builder, true);
    jit_builder_branch(&builder, condition, other, join);
    jit_builder_set_block(&builder, other);
    JitValueId second = jit_builder_const_i64(&builder, 9);
    jit_builder_jump(&builder, join);
    jit_builder_set_block(&builder, join);
    JitValueId values[] = {first, second};
    JitImmediate zero = {0};
    JitValueId result = jit_builder_emit_value(&builder, JIT_OP_PHI,
        jit_type_exact(JIT_TYPE_I64, JIT_KNOWN_INT), values, 2, zero, 0);
    jit_builder_return(&builder, result);
    jit_region_rebuild_cfg(&region);
    CHECK(jit_opt_branch_fold(&region));
    const JitInst* phi = jit_region_inst_const(&region, jit_region_value_const(&region, result)->def);
    CHECK(phi->operands.count == 1);
    CHECK(jit_inst_operands(&region, phi)[0] == second);
    CHECK(jit_region_block_const(&region, join)->predecessors.length == 1);
    jit_region_destroy(&region);
}

static void test_conditional_constant_cascade(bool known_condition) {
    JitRegion region;
    jit_region_init(&region, JIT_REGION_FUNCTION, NULL, 0, -1);
    JitBlockId entry = jit_region_add_block(&region, 1, JIT_BLOCK_ENTRY);
    JitBlockId left = jit_region_add_block(&region, 1, 0);
    JitBlockId right = jit_region_add_block(&region, 1, 0);
    JitBlockId join = jit_region_add_block(&region, 1, 0);
    JitBuilder builder;
    jit_builder_init(&builder, &region, entry);
    JitImmediate zero = {0};
    JitTypeInfo integer = jit_type_exact(JIT_TYPE_I64, JIT_KNOWN_INT);
    JitTypeInfo boolean = jit_type_exact(JIT_TYPE_BOOL, JIT_KNOWN_BOOL);
    JitValueId one = jit_builder_const_i64(&builder, 1);
    JitValueId three = jit_builder_const_i64(&builder, 3);
    JitValueId condition = known_condition ? jit_builder_const_bool(&builder, true)
        : jit_builder_emit_value(&builder, JIT_OP_GUARDED_REG, boolean, NULL, 0, zero, 0);
    jit_builder_branch(&builder, condition, left, right);
    jit_builder_set_block(&builder, left);
    JitValueId a = jit_builder_const_i64(&builder, 1);
    jit_builder_jump(&builder, join);
    jit_builder_set_block(&builder, right);
    JitValueId b = jit_builder_const_i64(&builder, 2);
    jit_builder_jump(&builder, join);
    jit_builder_set_block(&builder, join);
    JitValueId incoming[] = {a, b};
    JitValueId phi = jit_builder_emit_value(&builder, JIT_OP_PHI, integer, incoming, 2, zero, 0);
    JitValueId add_args[] = {phi, one};
    JitValueId sum = jit_builder_emit_value(&builder, JIT_OP_ADD_I64, integer, add_args, 2, zero, 0);
    JitValueId cmp_args[] = {sum, three};
    JitValueId comparison = jit_builder_emit_value(&builder, JIT_OP_LT_I64, boolean, cmp_args, 2, zero, 0);
    jit_builder_return(&builder, comparison);
    jit_region_rebuild_cfg(&region);
    CHECK(jit_opt_conditional_constants(&region) == known_condition);
    const JitInst* result = jit_region_inst_const(&region, jit_region_value_const(&region, comparison)->def);
    CHECK(result->op == (known_condition ? JIT_OP_CONST_BOOL : JIT_OP_LT_I64));
    if(known_condition) CHECK(result->imm.u32 == 1);
    jit_region_destroy(&region);
}

static void test_conditional_float_zero(bool same_bits) {
    JitRegion region;
    jit_region_init(&region, JIT_REGION_FUNCTION, NULL, 0, -1);
    JitBlockId entry = jit_region_add_block(&region, 1, JIT_BLOCK_ENTRY);
    JitBlockId left = jit_region_add_block(&region, 1, 0);
    JitBlockId right = jit_region_add_block(&region, 1, 0);
    JitBlockId join = jit_region_add_block(&region, 1, 0);
    JitBuilder builder;
    jit_builder_init(&builder, &region, entry);
    JitImmediate zero = {0};
    JitValueId condition = jit_builder_emit_value(&builder, JIT_OP_GUARDED_REG,
        jit_type_exact(JIT_TYPE_BOOL, JIT_KNOWN_BOOL), NULL, 0, zero, 0);
    jit_builder_branch(&builder, condition, left, right);
    jit_builder_set_block(&builder, left);
    JitValueId a = jit_builder_const_f64(&builder, -0.0);
    jit_builder_jump(&builder, join);
    jit_builder_set_block(&builder, right);
    JitValueId b = jit_builder_const_f64(&builder, same_bits ? -0.0 : 0.0);
    jit_builder_jump(&builder, join);
    jit_builder_set_block(&builder, join);
    JitValueId incoming[] = {a, b};
    JitValueId result = jit_builder_emit_value(&builder, JIT_OP_PHI,
        jit_type_exact(JIT_TYPE_F64, JIT_KNOWN_FLOAT), incoming, 2, zero, 0);
    jit_builder_return(&builder, result);
    jit_region_rebuild_cfg(&region);
    CHECK(jit_opt_conditional_constants(&region) == same_bits);
    const JitInst* phi = jit_region_inst_const(&region, jit_region_value_const(&region, result)->def);
    CHECK(phi->op == (same_bits ? JIT_OP_CONST_F64 : JIT_OP_PHI));
    if(same_bits) CHECK(phi->imm.u64 == UINT64_C(0x8000000000000000));
    jit_region_destroy(&region);
}

static void test_conditional_overflow(void) {
    JitRegion region;
    jit_region_init(&region, JIT_REGION_FUNCTION, NULL, 0, -1);
    JitBlockId entry = jit_region_add_block(&region, 1, JIT_BLOCK_ENTRY);
    JitBlockId left = jit_region_add_block(&region, 1, 0);
    JitBlockId right = jit_region_add_block(&region, 1, 0);
    JitBlockId join = jit_region_add_block(&region, 1, 0);
    JitBuilder builder;
    jit_builder_init(&builder, &region, entry);
    JitImmediate zero = {0};
    JitTypeInfo integer = jit_type_exact(JIT_TYPE_I64, JIT_KNOWN_INT);
    JitValueId condition = jit_builder_emit_value(&builder, JIT_OP_GUARDED_REG,
        jit_type_exact(JIT_TYPE_BOOL, JIT_KNOWN_BOOL), NULL, 0, zero, 0);
    JitValueId one = jit_builder_const_i64(&builder, 1);
    jit_builder_branch(&builder, condition, left, right);
    jit_builder_set_block(&builder, left);
    JitValueId a = jit_builder_const_i64(&builder, INT64_MAX);
    jit_builder_jump(&builder, join);
    jit_builder_set_block(&builder, right);
    JitValueId b = jit_builder_const_i64(&builder, INT64_MAX);
    jit_builder_jump(&builder, join);
    jit_builder_set_block(&builder, join);
    JitValueId incoming[] = {a, b};
    JitValueId phi = jit_builder_emit_value(&builder, JIT_OP_PHI, integer, incoming, 2, zero, 0);
    JitValueId args[] = {phi, one};
    JitValueId result = jit_builder_emit_value(&builder, JIT_OP_ADD_I64, integer, args, 2, zero, 0);
    jit_builder_return(&builder, result);
    jit_region_rebuild_cfg(&region);
    CHECK(jit_opt_conditional_constants(&region));
    CHECK(jit_region_inst_const(&region, jit_region_value_const(&region, phi)->def)->op == JIT_OP_CONST_I64);
    CHECK(jit_region_inst_const(&region, jit_region_value_const(&region, result)->def)->op == JIT_OP_ADD_I64);
    jit_region_destroy(&region);
}

int main(void) {
    test_optimizer_round_limit();
    test_simple();
    test_loop_fused();
    test_diamond();
    test_fused_register_compare();
    test_const_pool();
    test_unsupported_and_errors();
    test_invalid_register();
    test_many_blocks();
    test_integer_optimizations();
    test_redundant_guards();
    test_global_guards(0);
    test_global_guards(1);
    test_global_guards(2);
    test_global_guards(3);
    test_global_gvn(false);
    test_global_gvn(true);
    test_licm(false);
    test_licm(true);
    test_cfg_and_constants(false, false, false);
    test_cfg_and_constants(true, false, false);
    test_cfg_and_constants(false, true, false);
    test_cfg_and_constants(false, false, true);
    test_cfg_and_constants(true, false, true);
    test_fold_removes_phi_edge();
    test_conditional_constant_cascade(true);
    test_conditional_constant_cascade(false);
    test_conditional_float_zero(true);
    test_conditional_float_zero(false);
    test_conditional_overflow();
    puts("RegVM -> MIR tests passed");
    return 0;
}
