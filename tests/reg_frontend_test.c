#include "tinypy/jit/reg_frontend.h"
#include "tinypy/jit/backend.h"
#include "tinypy/jit/optimizer.h"
#include "tinypy/jit/regalloc.h"
#include "tinypy/interpreter/regvm.h"
#include "tinypy/compiler/arena.h"
#if defined(TINYPY_ENABLE_JIT) && TINYPY_ENABLE_JIT
#include "tinypy/jit/sljitConfigPre.h"
#endif
#include "tinypy/objects/codeobject.h"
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

static void test_frontend_arena(void) {
    FrontendArena__trim_cache(); /* fresh blocks: earlier tests may have cached larger ones */
    FrontendArena arena = {0};
    unsigned char* first = FrontendArena__alloc(&arena, 1);
    CHECK(first != NULL);
    CHECK((uintptr_t)first % FRONTEND_ARENA_ALIGN == 0);
    *first = 42;
    unsigned char* second = FrontendArena__alloc(&arena, 3);
    CHECK(second == first + FRONTEND_ARENA_ALIGN); /* 8-byte rounding, same block */
    void* large = FrontendArena__alloc(&arena, 20000);
    CHECK(large != NULL);
    CHECK((uintptr_t)large % FRONTEND_ARENA_ALIGN == 0);
    CHECK(*first == 42);
    /* An oversized request gets its own block: the current one keeps serving. */
    unsigned char* after_large = FrontendArena__alloc(&arena, 8);
    CHECK(after_large == second + FRONTEND_ARENA_ALIGN);
    c11_vector values;
    c11_vector__ctor(&values, sizeof(int));
    for(int i = 0; i < 3000; i++) FrontendArena__push(int, &arena, &values, i);
    for(int i = 0; i < 3000; i++) CHECK(c11__getitem(int, &values, i) == i);
    /* The last allocation grows in place. */
    c11_vector grow;
    c11_vector__ctor(&grow, sizeof(int));
    FrontendArena__reserve(&arena, &grow, 4);
    void* grow_data = grow.data;
    FrontendArena__reserve(&arena, &grow, 64);
    CHECK(grow.data == grow_data && grow.capacity == 64);
    FrontendArena__shrink_last(&arena, grow.data, 64 * sizeof(int), 4 * sizeof(int));
    CHECK(FrontendArena__alloc(&arena, 8) == (unsigned char*)grow_data + 4 * sizeof(int));
    CHECK(FrontendArena__alloc(&arena, SIZE_MAX) == NULL);
    CHECK(FrontendArena__calloc(&arena, SIZE_MAX, 2) == NULL);
    unsigned char* zeroed = FrontendArena__calloc(&arena, 128, 1);
    CHECK(zeroed != NULL);
    for(int i = 0; i < 128; i++) CHECK(zeroed[i] == 0);
#if defined(TINYPY_ENABLE_JIT) && TINYPY_ENABLE_JIT
    void* scratch = tinypy_sljit_alloc(32, &arena);
    CHECK(scratch != NULL);
    tinypy_sljit_free(scratch, &arena);
    void* fallback = tinypy_sljit_alloc(32, NULL);
    CHECK(fallback != NULL);
    tinypy_sljit_free(fallback, NULL);
#endif
    FrontendArena__reset(&arena);
    CHECK(arena.head != NULL && arena.head->next == NULL && arena.cur == arena.head->data);
    CHECK(FrontendArena__alloc(&arena, 128) == arena.head->data);
    FrontendArena__destroy(&arena);
    CHECK(arena.head == NULL && arena.cur == NULL);
    FrontendArena__destroy(&arena);
    FrontendArena__trim_cache();
}

static void test_default_optimizer(void) {
    JitRegion region;
    jit_region_init(&region, JIT_REGION_FUNCTION, NULL, 0, -1);
    JitBlockId entry = jit_region_add_block(&region, 1, JIT_BLOCK_ENTRY);
    JitBuilder builder;
    jit_builder_init(&builder, &region, entry);
    JitValueId args[] = {jit_builder_const_i64(&builder, 37), jit_builder_const_i64(&builder, 5)};
    JitImmediate zero = {0};
    JitValueId sum = jit_builder_emit_value(&builder, JIT_OP_ADD_I64,
        jit_type_exact(JIT_TYPE_I64, JIT_KNOWN_INT), args, 2, zero, 0);
    jit_builder_return(&builder, sum);
    char reason[256];
    CHECK(jit_optimizer_run_default(&region, reason, sizeof(reason)));
    const JitInst* result = jit_region_inst_const(&region, jit_region_value_const(&region, sum)->def);
    CHECK(result->op == JIT_OP_CONST_I64);
    CHECK(result->imm.i64 == 42);
    jit_region_destroy(&region);

    jit_region_init(&region, JIT_REGION_FUNCTION, NULL, 0, -1);
    CHECK(!jit_optimizer_run_default(&region, reason, sizeof(reason)));
    CHECK(reason[0] != '\0');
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
    JitRegion second = lower(&code, NULL);
    char reason[256];
    CHECK(jit_region_verify(&region, reason, sizeof(reason)));
    jit_region_destroy(&second);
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
    c11_vector__ctor(&source.source_locations, sizeof(BytecodeEx));
    py_TValue value;
    memset(&value, 0, sizeof(value));
    c11_vector__push(py_TValue, &source.consts, value);
    JitRegFrontendStats stats;
    bool ok = jit_lower_regcode_to_mir(&code, &source, NULL, &region, &stats, &error);
    CHECK(ok);
    jit_region_destroy(&region);
    c11_vector__dtor(&source.consts);
    c11_vector__dtor(&source.source_locations);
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

static void test_scratch_spills(bool scratch, bool result_scratch) {
    JitLirFunction lir;
    jit_lir_init(&lir, 0, 0);
    if(scratch) jit_lir_enable_scratch(&lir);
    JitLirBlockId block = jit_lir_add_block(&lir, JIT_INVALID_BLOCK, 1, JIT_LIR_BLOCK_ENTRY);
    lir.entry_block = block;
    JitTypeInfo type = jit_type_exact(JIT_TYPE_I64, JIT_KNOWN_INT);
    JitLirOperand values[8];
    JitSourceLocation source = {-1, -1};
    JitImmediate imm = {0};
    for(int i = 0; i < 8; i++) {
        JitVRegId reg = jit_lir_new_vreg(&lir, JIT_VREG_GPR, type, JIT_INVALID_VALUE);
        values[i] = jit_lir_vreg(reg, type);
        jit_lir_emit(&lir, block, JIT_LIR_INPUT, &values[i], 1, NULL, 0, imm, 0, 0, 0,
                     0, JIT_INVALID_LIR_BLOCK, JIT_INVALID_LIR_BLOCK, JIT_INVALID_LIR_STATE, source);
    }
    jit_lir_emit(&lir, block, JIT_LIR_CALL, NULL, 0, NULL, 0, imm, 0, 0, 0,
                 JIT_LIR_FLAG_CALL, JIT_INVALID_LIR_BLOCK, JIT_INVALID_LIR_BLOCK, JIT_INVALID_LIR_STATE, source);
    JitLirOperand sum = values[0];
    for(int i = 1; i < 8; i++) {
        JitLirOperand operands[] = {sum, values[i]};
        JitVRegId reg = jit_lir_new_vreg(&lir, JIT_VREG_GPR, type, JIT_INVALID_VALUE);
        sum = jit_lir_vreg(reg, type);
        jit_lir_emit(&lir, block, JIT_LIR_ADD_I64, &sum, 1, operands, 2, imm, 0, 0, 0,
                     0, JIT_INVALID_LIR_BLOCK, JIT_INVALID_LIR_BLOCK, JIT_INVALID_LIR_STATE, source);
    }
    jit_lir_emit(&lir, block, JIT_LIR_RETURN, NULL, 0, &sum, 1, imm, 0, 0, 0,
                 0, JIT_INVALID_LIR_BLOCK, JIT_INVALID_LIR_BLOCK, JIT_INVALID_LIR_STATE, source);
    JitGraphColorConfig config;
    jit_graph_color_config_init(&config);
    config.gpr_scratch_count = 4;
    config.gpr_saved_count = 2;
    JitRegAllocResult result;
    jit_regalloc_result_init(&result);
    if(result_scratch) jit_regalloc_result_use_scratch(&result, &lir.scratch);
    char error[256];
    CHECK(jit_graph_color_allocate(&lir, &config, &result, error, sizeof(error)));
    CHECK(result.stats.spill_rounds > 0 && result.stats.spill_loads > 0 && result.stats.spill_stores > 0);
    CHECK(jit_regalloc_apply(&lir, &result, error, sizeof(error)));
    if(!jit_lir_verify(&lir, error, sizeof(error))) {
        fprintf(stderr, "LIR verification: %s\n", error);
        exit(1);
    }
    CHECK(result.locations.length > 0);
    if(result_scratch) {
        jit_regalloc_result_destroy(&result);
        jit_lir_destroy(&lir);
    } else {
        jit_lir_destroy(&lir);
        CHECK(result.locations.length > 0);
        jit_regalloc_result_destroy(&result);
    }
}

static void test_scratch_parallel_copy(bool scratch) {
    JitLirFunction lir;
    jit_lir_init(&lir, 0, 0);
    if(scratch) jit_lir_enable_scratch(&lir);
    JitLirBlockId from = jit_lir_add_block(&lir, JIT_INVALID_BLOCK, 1, JIT_LIR_BLOCK_ENTRY);
    JitLirBlockId to = jit_lir_add_block(&lir, JIT_INVALID_BLOCK, 1, 0);
    lir.entry_block = from;
    JitTypeInfo type = jit_type_exact(JIT_TYPE_I64, JIT_KNOWN_INT);
    JitLirOperand a = jit_lir_vreg(jit_lir_new_vreg(&lir, JIT_VREG_GPR, type, JIT_INVALID_VALUE), type);
    JitLirOperand b = jit_lir_vreg(jit_lir_new_vreg(&lir, JIT_VREG_GPR, type, JIT_INVALID_VALUE), type);
    JitImmediate imm = {0};
    JitSourceLocation source = {-1, -1};
    jit_lir_emit(&lir, from, JIT_LIR_JUMP, NULL, 0, NULL, 0, imm, 0, 0, 0,
                 0, to, JIT_INVALID_LIR_BLOCK, JIT_INVALID_LIR_STATE, source);
    jit_lir_emit(&lir, to, JIT_LIR_RETURN, NULL, 0, &a, 1, imm, 0, 0, 0,
                 0, JIT_INVALID_LIR_BLOCK, JIT_INVALID_LIR_BLOCK, JIT_INVALID_LIR_STATE, source);
    CHECK(jit_lir_add_edge_copy(&lir, from, to, a, b));
    CHECK(jit_lir_add_edge_copy(&lir, from, to, b, a));
    char error[256];
    CHECK(jit_lir_resolve_parallel_copies(&lir, error, sizeof(error)));
    CHECK(lir.vregs.length == 3);
    CHECK(jit_lir_block(&lir, from)->insts.length == 4);
    CHECK(jit_lir_verify(&lir, error, sizeof(error)));
    jit_lir_destroy(&lir);
}

static void test_licm(bool side_entry, bool scratch) {
    JitRegion region;
    jit_region_init(&region, JIT_REGION_FUNCTION, NULL, 0, -1);
    if(scratch) jit_region_enable_scratch(&region);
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
    options.use_scratch = scratch;
    CHECK(jit_lower_mir_to_lir(&region, &options, &lir, NULL, &backend_error));
    jit_region_destroy(&region);
    CHECK(jit_lir_verify(&lir, error, sizeof(error)));
    jit_lir_destroy(&lir);
}

static void test_cfg_and_constants(bool side_entry, bool keep_state, bool fold_constants, bool scratch) {
    JitRegion region;
    jit_region_init(&region, JIT_REGION_FUNCTION, NULL, 0, -1);
    if(scratch) jit_region_enable_scratch(&region);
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
    options.use_scratch = scratch;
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

static RegCode* install_iter_unpack_test(const char* name, bool copy_item, bool no_jit) {
    py_Ref value = py_getglobal(py_name(name));
    CHECK(value != NULL && value->type == tp_function);
    Function* fn = py_touserdata(value);
    RegCode* code = RegVM__ensure_code(fn->decl);
    CHECK(code != NULL);
    c11_vector__clear(&code->code);
    c11_vector__clear(&code->source_ip);
    code->nregs = 10;
    code->no_jit = no_jit;
    code->trivial_return = 0;
    code_add(code, RBC_ABC(RBC_GET_ITER, 1, 0, 0));
    code_add(code, RBC_ASBX(RBC_LOAD_I16, 7, 0));
    const int loop = code->code.length;
    code_add(code, RBC_ASBX(RBC_FOR_ITER, 1, 0));
    if(copy_item) {
        code_add(code, RBC_ABC(RBC_MOVE, 4, 2, 0));
    } else {
        code_add(code, RBC_ASBX(RBC_LOAD_I16, 4, 7));
        code_add(code, RBC_ABC(RBC_MOVE, 8, 4, 0));
        code_add(code, RBC_ABX(RBC_LOAD_CONST, 9, 0));
    }
    code_add(code, RBC_ABC(RBC_UNPACK_SEQUENCE, 5, 2, 2));
    if(copy_item) {
        code_add(code, RBC_ASBX(RBC_LOAD_I16, 9, 0));
        code_add(code, RBC_ABC(RBC_LOAD_SUBSCR, 8, 4, 9));
    }
    code_add(code, RBC_ABC(RBC_ADD, 7, 7, 8));
    code_add(code, RBC_ABC(RBC_ADD, 7, 7, 5));
    code_add(code, RBC_ABC(RBC_ADD, 7, 7, 6));
    code_add(code, RBC_ASBX(RBC_JUMP, 0, loop - code->code.length));
    const int end = code->code.length;
    code_add(code, RBC_ABC(RBC_RETURN, 7, 0, 0));
    c11__setitem(RegBytecode, &code->code, loop, RBC_ASBX(RBC_FOR_ITER, 1, end - loop));
    for(int pc = 0; pc < code->source_ip.length; pc++)
        c11__setitem(int32_t, &code->source_ip, pc, 0);
    RegLowerError error;
    CHECK(RegCode__verify(code, &fn->decl->code, &error));
    RegCode__reset_runtime(code);
    CHECK(RegCode__iter_unpack_offset(code, loop) == (copy_item ? 2 : 4));
    CHECK(RBC_OP(c11__getitem(RegBytecode, &code->code, loop)) == RBC_FOR_UNPACK);
    return code;
}

static RegCode* install_iter_unpack_side_entry(const char* name, bool enter_prep) {
    py_Ref value = py_getglobal(py_name(name));
    CHECK(value != NULL && value->type == tp_function);
    Function* fn = py_touserdata(value);
    RegCode* code = RegVM__ensure_code(fn->decl);
    CHECK(code != NULL);
    c11_vector__clear(&code->code);
    c11_vector__clear(&code->source_ip);
    code->nregs = 8;
    code->trivial_return = 0;
    code_add(code, RBC_ABC(RBC_MOVE, 2, 0, 0));
    code_add(code, RBC_ASBX(RBC_JUMP_IF_TRUE, 1, enter_prep ? 3 : 4));
    code_add(code, RBC_ABC(RBC_GET_ITER, 1, 0, 0));
    code_add(code, RBC_ASBX(RBC_FOR_ITER, 1, 4));
    code_add(code, RBC_ABC(RBC_MOVE, 4, 2, 0));
    code_add(code, RBC_ABC(RBC_UNPACK_SEQUENCE, 5, 2, 2));
    code_add(code, RBC_ABC(RBC_ADD, 7, 5, 6));
    code_add(code, RBC_ABC(RBC_RETURN, 7, 0, 0));
    for(int pc = 0; pc < code->source_ip.length; pc++)
        c11__setitem(int32_t, &code->source_ip, pc, 0);
    RegLowerError error;
    CHECK(RegCode__verify(code, &fn->decl->code, &error));
    RegCode__reset_runtime(code);
    return code;
}

static unsigned iter_trace_events;

static void test_iter_unpack_detection(void) {
    RegCode code;
    code_init(&code, 8);
    code_add(&code, RBC_ASBX(RBC_FOR_ITER, 1, 4));
    code_add(&code, RBC_ABC(RBC_NOP, 0, 0, 0));
    code_add(&code, RBC_ABC(RBC_MOVE, 4, 2, 0));
    code_add(&code, RBC_ABC(RBC_UNPACK_SEQUENCE, 5, 2, 2));
    CHECK(RegCode__iter_unpack_offset(&code, 0) == 3);
    c11__setitem(RegBytecode, &code.code, 2, RBC_ABC(RBC_MOVE, 2, 4, 0));
    CHECK(RegCode__iter_unpack_offset(&code, 0) == 0);
    c11__setitem(RegBytecode, &code.code, 2, RBC_ABC(RBC_CALL, 4, 0, 0));
    CHECK(RegCode__iter_unpack_offset(&code, 0) == 0);
    c11__setitem(RegBytecode, &code.code, 2, RBC_ABC(RBC_MOVE, 4, 2, 0));
    c11__setitem(RegBytecode, &code.code, 3, RBC_ABC(RBC_UNPACK_SEQUENCE, 5, 3, 2));
    CHECK(RegCode__iter_unpack_offset(&code, 0) == 0);
    code_destroy(&code);
}

static void iter_trace(py_Frame* frame, enum py_TraceEvent event) {
    if(event == TRACE_EVENT_LINE &&
       strcmp(frame->co->name->data, "iter_copy_jit") == 0)
        iter_trace_events++;
}

static bool enable_iter_trace(int argc, py_Ref argv) {
    (void)argc;
    (void)argv;
    py_sys_settrace(iter_trace, true);
    py_newnone(py_retval());
    return true;
}

static RegCode* frontend_code(const char* name) {
    py_Ref value = py_getglobal(py_name(name));
    CHECK(value != NULL && value->type == tp_function);
    RegCode* code = RegVM__ensure_code(((Function*)py_touserdata(value))->decl);
    CHECK(code != NULL);
    return code;
}

static int count_opcode(const RegCode* code, RegOpcode op) {
    int count = 0;
    for(int pc = 0; pc < code->code.length; pc++)
        count += RBC_OP(c11__getitem(RegBytecode, &code->code, pc)) == op;
    return count;
}

static void test_static_frontend_fusions(void) {
    CHECK(py_exec(
        "def frontend_iter(items):\n"
        "    total = 0\n"
        "    for left, right in items:\n"
        "        total += left + right\n"
        "    return total\n"
        "def frontend_subscript(items, index): return items[index] + 1\n"
        "def frontend_prep(items, index): return items[index] + 12345\n"
        "def frontend_power(items, index): return items[index] ** 123\n"
        "def frontend_nested(items, index, value): return items[index] + (value + 12345)\n"
        "def frontend_call(items, index, function): return items[index] + function()\n"
        "def frontend_commit(items):\n"
        "    items[0] += 1\n"
        "    return items[0]\n",
        "<static-fusion-test>", EXEC_MODE, NULL));
    RegCode* iter = frontend_code("frontend_iter");
    RegCode* subscript = frontend_code("frontend_subscript");
    RegCode* prep = frontend_code("frontend_prep");
    RegCode* power = frontend_code("frontend_power");
    RegCode* nested = frontend_code("frontend_nested");
    RegCode* call = frontend_code("frontend_call");
    RegCode* commit = frontend_code("frontend_commit");
    CHECK(count_opcode(iter, RBC_FOR_UNPACK) == 1);
    CHECK(count_opcode(subscript, RBC_LOAD_SUBSCR_OP) == 1);
    CHECK(count_opcode(prep, RBC_LOAD_SUBSCR_OP) == 1);
    CHECK(count_opcode(power, RBC_LOAD_SUBSCR_OP) == 1);
    CHECK(count_opcode(nested, RBC_LOAD_SUBSCR_OP) == 0);
    CHECK(count_opcode(call, RBC_LOAD_SUBSCR_OP) == 0);
    CHECK(count_opcode(commit, RBC_LOAD_SUBSCR_OP) == 0);
    CHECK(py_exec("assert frontend_iter({1: 2}.items()) == 3\n",
                  "<static-fusion-test>", EXEC_MODE, NULL));
    CHECK(count_opcode(iter, RBC_FOR_DICT_UNPACK) == 1);
    RegCode__reset_runtime(iter);
    RegCode__reset_runtime(subscript);
    RegCode__reset_runtime(prep);
    RegCode__reset_runtime(power);
    CHECK(count_opcode(iter, RBC_FOR_UNPACK) == 1);
    CHECK(count_opcode(subscript, RBC_LOAD_SUBSCR_OP) == 1);
    CHECK(count_opcode(prep, RBC_LOAD_SUBSCR_OP) == 1);
    CHECK(count_opcode(power, RBC_LOAD_SUBSCR_OP) == 1);
    CHECK(py_exec(
        "assert frontend_iter([(1, 2), [3, 4]]) == 10\n"
        "assert frontend_subscript([4], 0) == 5\n"
        "assert frontend_subscript([2.5], 0) == 3.5\n"
        "assert frontend_prep([5], 0) == 12350\n"
        "assert frontend_power([1], 0) == 1\n"
        "assert frontend_nested([5], 0, 4) == 12354\n"
        "assert frontend_call([2], 0, lambda: 3) == 5\n"
        "values = [1]\n"
        "assert frontend_commit(values) == 2 and values == [2]\n",
        "<static-fusion-test>", EXEC_MODE, NULL));
}

static void test_nonadjacent_iter_unpack(void) {
    py_initialize();
    test_frontend_arena();
    test_static_frontend_fusions();
    CHECK(py_exec("def iter_copy_interp(items): return 0\n"
                  "def iter_copy_jit(items): return 0\n"
                  "def iter_prep_jit(items): return 'prepared'\n"
                  "def iter_side_entry(items, direct): return 0\n"
                  "def iter_side_prep(items, direct): return 0\n",
                  "<iter-unpack-test>", EXEC_MODE, NULL));
    RegCode* interp = install_iter_unpack_test("iter_copy_interp", true, true);
    RegCode* copy = install_iter_unpack_test("iter_copy_jit", true, false);
    RegCode* prep = install_iter_unpack_test("iter_prep_jit", false, false);
    RegCode* side = install_iter_unpack_side_entry("iter_side_entry", false);
    RegCode* side_prep = install_iter_unpack_side_entry("iter_side_prep", true);
    py_TValue enable;
    py_newnativefunc(&enable, enable_iter_trace);
    py_setglobal(py_name("enable_iter_trace"), &enable);
    const char* test =
        "for i in range(80):\n"
        "    assert iter_copy_interp([(1, 2), [3, 4]]) == 14\n"
        "    assert iter_copy_jit([(1, 2), [3, 4]]) == 14\n"
        "    assert iter_prep_jit([(1, 2), [3, 4]]) == 24\n"
        "    assert iter_side_entry([(1, 2)], False) == 3\n"
        "    assert iter_side_entry((1, 2), True) == 3\n"
        "    assert iter_side_prep([(1, 2)], False) == 3\n"
        "    assert iter_side_prep((1, 2), True) == 3\n"
        "assert iter_copy_interp({1: 2, 3: 4}.items()) == 14\n"
        "assert iter_copy_jit({1: 2, 3: 4}.items()) == 14\n"
        "assert iter_prep_jit({1: 2, 3: 4}.items()) == 24\n"
        "assert iter_copy_jit([]) == 0\n"
        "import gc\n"
        "events = []\n"
        "def stream():\n"
        "    events.append(1)\n"
        "    yield (1, 2)\n"
        "    gc.collect()\n"
        "    events.append(2)\n"
        "    yield (3, 4)\n"
        "assert iter_copy_jit(stream()) == 14\n"
        "assert events == [1, 2]\n"
        "def broken_stream():\n"
        "    yield (1, 2)\n"
        "    raise RuntimeError('iterator failure')\n"
        "try:\n"
        "    iter_copy_jit(broken_stream())\n"
        "    assert False\n"
        "except RuntimeError as exc:\n"
        "    assert str(exc) == 'iterator failure'\n"
        "try:\n"
        "    iter_copy_jit([(1, 2), (3,)])\n"
        "    assert False\n"
        "except ValueError:\n"
        "    pass\n"
        "def traced_stream():\n"
        "    yield (1, 2)\n"
        "    enable_iter_trace()\n"
        "    yield (3, 4)\n"
        "assert iter_copy_jit(traced_stream()) == 14\n";
    if(!py_exec(test, "<iter-unpack-test>", EXEC_MODE, NULL)) {
        py_printexc();
        CHECK(false);
    }
    CHECK(RBC_OP(c11__getitem(RegBytecode, &interp->code, 2)) == RBC_FOR_UNPACK);
    CHECK(RBC_OP(c11__getitem(RegBytecode, &copy->code, 2)) == RBC_FOR_UNPACK);
    CHECK(RBC_OP(c11__getitem(RegBytecode, &prep->code, 2)) == RBC_FOR_UNPACK);
    CHECK(copy->jit_code != NULL && prep->jit_code != NULL && side->jit_code != NULL &&
          side_prep->jit_code != NULL);
    CHECK(iter_trace_events > 0);
    py_sys_settrace(NULL, true);
    iter_trace_events = 0;
    CHECK(py_exec("def traced_exhaustion():\n"
                  "    yield (1, 2)\n"
                  "    enable_iter_trace()\n"
                  "assert iter_copy_jit(traced_exhaustion()) == 4\n",
                  "<iter-unpack-test>", EXEC_MODE, NULL));
    CHECK(iter_trace_events > 0);
    py_sys_settrace(NULL, true);
    py_finalize();
}

int main(void) {
    test_optimizer_round_limit();
    test_default_optimizer();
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
    for(int scratch = 0; scratch < 2; scratch++) {
        test_scratch_spills(scratch, false);
        test_scratch_parallel_copy(scratch);
        test_licm(false, scratch);
        test_licm(true, scratch);
        test_cfg_and_constants(false, false, false, scratch);
        test_cfg_and_constants(true, false, false, scratch);
        test_cfg_and_constants(false, true, false, scratch);
        test_cfg_and_constants(false, false, true, scratch);
        test_cfg_and_constants(true, false, true, scratch);
    }
    test_scratch_spills(true, true);
    test_fold_removes_phi_edge();
    test_conditional_constant_cascade(true);
    test_conditional_constant_cascade(false);
    test_conditional_float_zero(true);
    test_conditional_float_zero(false);
    test_conditional_overflow();
    test_iter_unpack_detection();
    test_nonadjacent_iter_unpack();
    puts("RegVM -> MIR tests passed");
    return 0;
}
