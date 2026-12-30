#include "tinypy/jit/ir.h"
#include "tinypy/jit/scratch.h"

#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static JitImmediate jit_imm_zero(void) {
    JitImmediate imm;
    memset(&imm, 0, sizeof(imm));
    return imm;
}

JitTypeInfo jit_type_value(void) {
    JitTypeInfo type = {JIT_TYPE_VALUE, JIT_KNOWN_UNKNOWN, false, true};
    return type;
}

JitTypeInfo jit_type_exact(JitType representation, JitKnownType known_type) {
    JitTypeInfo type = {representation, known_type, true,
                            known_type == JIT_KNOWN_NONE || known_type == JIT_KNOWN_NIL};
    return type;
}

JitTypeInfo jit_type_unknown(JitType representation) {
    JitTypeInfo type = {representation, JIT_KNOWN_UNKNOWN, false, true};
    return type;
}

bool jit_type_equal(JitTypeInfo a, JitTypeInfo b) {
    return a.representation == b.representation && a.known_type == b.known_type &&
           a.exact == b.exact && a.nullable == b.nullable;
}

uint32_t jit_opcode_effects(JitOpcode op) {
    switch(op) {
        case JIT_OP_NOP:
        case JIT_OP_PHI:
        case JIT_OP_VM:
        case JIT_OP_FRAME:
        case JIT_OP_LOCAL:
        case JIT_OP_STACK_VALUE:
        case JIT_OP_CONST_NONE:
        case JIT_OP_CONST_NIL:
        case JIT_OP_CONST_ELLIPSIS:
        case JIT_OP_CONST_BOOL:
        case JIT_OP_CONST_I64:
        case JIT_OP_CONST_F64:
        case JIT_OP_CONST_POOL:
        case JIT_OP_BOX_I64:
        case JIT_OP_BOX_F64:
        case JIT_OP_BOX_BOOL:
        case JIT_OP_UNBOX_I64:
        case JIT_OP_UNBOX_F64:
        case JIT_OP_UNBOX_BOOL:
        case JIT_OP_IS_TYPE:
        case JIT_OP_EXTRACT_TOKEN:
        case JIT_OP_IS_IDENTICAL:
        case JIT_OP_NOT_BOOL:
        case JIT_OP_ADD_I64:
        case JIT_OP_SUB_I64:
        case JIT_OP_MUL_I64:
        case JIT_OP_DIV_I64:
        case JIT_OP_MOD_I64:
        case JIT_OP_AND_I64:
        case JIT_OP_OR_I64:
        case JIT_OP_XOR_I64:
        case JIT_OP_SHL_I64:
        case JIT_OP_SHR_I64:
        case JIT_OP_NEG_I64:
        case JIT_OP_NOT_I64:
        case JIT_OP_ADD_F64:
        case JIT_OP_SUB_F64:
        case JIT_OP_MUL_F64:
        case JIT_OP_DIV_F64:
        case JIT_OP_NEG_F64:
        case JIT_OP_I64_TO_F64:
        case JIT_OP_EQ_I64:
        case JIT_OP_NE_I64:
        case JIT_OP_LT_I64:
        case JIT_OP_LE_I64:
        case JIT_OP_GT_I64:
        case JIT_OP_GE_I64:
        case JIT_OP_EQ_F64:
        case JIT_OP_NE_F64:
        case JIT_OP_LT_F64:
        case JIT_OP_LE_F64:
        case JIT_OP_GT_F64:
        case JIT_OP_GE_F64:
            return JIT_EFFECT_NONE;

        case JIT_OP_FLOORDIV_F64:
        case JIT_OP_MOD_F64:
            return JIT_EFFECT_CALL | JIT_EFFECT_RAISE;
        case JIT_OP_POW_F64:
            return JIT_EFFECT_CALL;

        case JIT_OP_LOAD_LOCAL:
            return JIT_EFFECT_READ_RUNTIME | JIT_EFFECT_RAISE;
        case JIT_OP_STORE_LOCAL:
            return JIT_EFFECT_WRITE_RUNTIME;

        case JIT_OP_LOAD_GLOBAL:
        case JIT_OP_LOAD_NONLOCAL:
            return JIT_EFFECT_READ_RUNTIME | JIT_EFFECT_READ_HEAP | JIT_EFFECT_RAISE;
        case JIT_OP_STORE_GLOBAL:
            return JIT_EFFECT_WRITE_RUNTIME | JIT_EFFECT_WRITE_HEAP | JIT_EFFECT_RAISE;

        case JIT_OP_ADD_VALUE:
        case JIT_OP_SUB_VALUE:
        case JIT_OP_MUL_VALUE:
        case JIT_OP_TRUEDIV_VALUE:
        case JIT_OP_FLOORDIV_VALUE:
        case JIT_OP_MOD_VALUE:
        case JIT_OP_POW_VALUE:
        case JIT_OP_EQ_VALUE:
        case JIT_OP_NE_VALUE:
        case JIT_OP_LT_VALUE:
        case JIT_OP_LE_VALUE:
        case JIT_OP_GT_VALUE:
        case JIT_OP_GE_VALUE:
        case JIT_OP_TRUTHY:
            return JIT_EFFECT_READ_RUNTIME | JIT_EFFECT_READ_HEAP | JIT_EFFECT_CALL |
                   JIT_EFFECT_RAISE;

        case JIT_OP_LOAD_ATTR:
        case JIT_OP_LOAD_METHOD:
        case JIT_OP_LOAD_SUBSCR:
        case JIT_OP_GET_ITER:
        case JIT_OP_ITER_NEXT:
            return JIT_EFFECT_READ_RUNTIME | JIT_EFFECT_READ_HEAP | JIT_EFFECT_CALL |
                   JIT_EFFECT_RAISE;

        case JIT_OP_STORE_ATTR:
        case JIT_OP_STORE_SUBSCR:
            return JIT_EFFECT_READ_RUNTIME | JIT_EFFECT_WRITE_RUNTIME | JIT_EFFECT_READ_HEAP |
                   JIT_EFFECT_WRITE_HEAP | JIT_EFFECT_CALL | JIT_EFFECT_RAISE;

        case JIT_OP_CALL:
        case JIT_OP_CALL_NATIVE:
        case JIT_OP_CALL_HELPER:
            return JIT_EFFECT_READ_RUNTIME | JIT_EFFECT_WRITE_RUNTIME | JIT_EFFECT_READ_HEAP |
                   JIT_EFFECT_WRITE_HEAP | JIT_EFFECT_ALLOCATE | JIT_EFFECT_CALL |
                   JIT_EFFECT_RAISE | JIT_EFFECT_BARRIER;

        case JIT_OP_BUILD_TUPLE:
        case JIT_OP_BUILD_LIST:
        case JIT_OP_BUILD_DICT:
        case JIT_OP_BUILD_SET:
            return JIT_EFFECT_WRITE_HEAP | JIT_EFFECT_ALLOCATE | JIT_EFFECT_RAISE |
                   JIT_EFFECT_BARRIER;

        case JIT_OP_JUMP:
        case JIT_OP_BRANCH:
        case JIT_OP_SWITCH:
        case JIT_OP_RETURN:
            return JIT_EFFECT_NONE;

        case JIT_OP_GUARDED_REG:
            return JIT_EFFECT_READ_RUNTIME | JIT_EFFECT_BARRIER;
        case JIT_OP_STORE_REG:
        case JIT_OP_SYNC_STATE:
        case JIT_OP_SLOT_CONST:
            return JIT_EFFECT_WRITE_RUNTIME | JIT_EFFECT_BARRIER;
        case JIT_OP_FIELD_EPOCH:
            return JIT_EFFECT_READ_RUNTIME | JIT_EFFECT_READ_HEAP;
        case JIT_OP_SPLICE_ENTER:
            return JIT_EFFECT_READ_RUNTIME | JIT_EFFECT_WRITE_RUNTIME | JIT_EFFECT_READ_HEAP | JIT_EFFECT_BARRIER;
        case JIT_OP_GLOBAL_SLOT:
            return JIT_EFFECT_READ_RUNTIME | JIT_EFFECT_WRITE_RUNTIME | JIT_EFFECT_READ_HEAP;
        case JIT_OP_LOAD_SLOT:
            return JIT_EFFECT_READ_RUNTIME | JIT_EFFECT_READ_HEAP;
        case JIT_OP_STORE_SLOT:
            return JIT_EFFECT_READ_RUNTIME | JIT_EFFECT_WRITE_HEAP;
        case JIT_OP_INLINE_CHECK:
        case JIT_OP_CHECK_METHOD:
        case JIT_OP_CHECK_TYPE:
        case JIT_OP_CHECK_HEADER:
        case JIT_OP_UNPACK_CHECK:
        case JIT_OP_LOAD_FIELD:
        case JIT_OP_OBJECT_SLOTS:
            return JIT_EFFECT_READ_RUNTIME | JIT_EFFECT_READ_HEAP;
        case JIT_OP_CONSTRUCT:
            return JIT_EFFECT_READ_RUNTIME | JIT_EFFECT_WRITE_RUNTIME | JIT_EFFECT_READ_HEAP |
                   JIT_EFFECT_WRITE_HEAP | JIT_EFFECT_ALLOCATE | JIT_EFFECT_CALL | JIT_EFFECT_RAISE;
        case JIT_OP_MATERIALIZE:
            return JIT_EFFECT_READ_RUNTIME | JIT_EFFECT_WRITE_RUNTIME | JIT_EFFECT_WRITE_HEAP |
                   JIT_EFFECT_ALLOCATE | JIT_EFFECT_CALL;
        case JIT_OP_RANGE_LOAD:
            return JIT_EFFECT_READ_RUNTIME | JIT_EFFECT_READ_HEAP;
        case JIT_OP_RANGE_STORE:
            return JIT_EFFECT_READ_RUNTIME | JIT_EFFECT_WRITE_HEAP;
        case JIT_OP_RANGE_MATERIALIZE:
            return JIT_EFFECT_READ_RUNTIME | JIT_EFFECT_WRITE_RUNTIME | JIT_EFFECT_ALLOCATE | JIT_EFFECT_CALL;
        case JIT_OP_RANGE_BOUND:
        case JIT_OP_INT_BOUND:
        case JIT_OP_ITEM_BOUNDS:
            return JIT_EFFECT_READ_RUNTIME;
        case JIT_OP_RANGE_VAR_SYNC:
            return JIT_EFFECT_READ_RUNTIME | JIT_EFFECT_WRITE_RUNTIME | JIT_EFFECT_READ_HEAP;
        case JIT_OP_ITEM_ADDR:
        case JIT_OP_ITEM_DATA:
        case JIT_OP_ITEM_LENGTH:
        case JIT_OP_ITEM_LOAD:
            return JIT_EFFECT_READ_RUNTIME | JIT_EFFECT_READ_HEAP;
        case JIT_OP_ITEM_STORE:
        case JIT_OP_FIELD_STORE:
            return JIT_EFFECT_READ_RUNTIME | JIT_EFFECT_READ_HEAP | JIT_EFFECT_WRITE_HEAP;
        case JIT_OP_TRUTH:
            return JIT_EFFECT_READ_RUNTIME | JIT_EFFECT_READ_HEAP;
        case JIT_OP_SELECT:
            return JIT_EFFECT_NONE;
        case JIT_OP_DICT_NEXT:
            return JIT_EFFECT_READ_HEAP;
        case JIT_OP_DICT_FIND:
            /* RAISE: it may leave through its resume state after the call. */
            return JIT_EFFECT_READ_RUNTIME | JIT_EFFECT_READ_HEAP | JIT_EFFECT_CALL | JIT_EFFECT_RAISE;
        case JIT_OP_SAFEPOINT:
        case JIT_OP_POLL:
            return JIT_EFFECT_READ_RUNTIME | JIT_EFFECT_WRITE_RUNTIME | JIT_EFFECT_CALL |
                   JIT_EFFECT_RAISE | JIT_EFFECT_BARRIER;

        case JIT_OP_YIELD:
        case JIT_OP_EXIT_INTERPRETER:
        case JIT_OP_ERROR:
            return JIT_EFFECT_WRITE_RUNTIME | JIT_EFFECT_BARRIER;

        case JIT_OP__COUNT: break;
    }
    return JIT_EFFECT_BARRIER;
}

const char* jit_opcode_name(JitOpcode op) {
#define CASE(name)                                                                                 \
    case JIT_OP_##name: return #name
    switch(op) {
        CASE(NOP);
        CASE(PHI);
        CASE(VM);
        CASE(FRAME);
        CASE(LOCAL);
        CASE(STACK_VALUE);
        CASE(CONST_NONE);
        CASE(CONST_NIL);
        CASE(CONST_ELLIPSIS);
        CASE(CONST_BOOL);
        CASE(CONST_I64);
        CASE(CONST_F64);
        CASE(CONST_POOL);
        CASE(LOAD_LOCAL);
        CASE(STORE_LOCAL);
        CASE(LOAD_GLOBAL);
        CASE(STORE_GLOBAL);
        CASE(LOAD_NONLOCAL);
        CASE(BOX_I64);
        CASE(BOX_F64);
        CASE(BOX_BOOL);
        CASE(UNBOX_I64);
        CASE(UNBOX_F64);
        CASE(UNBOX_BOOL);
        CASE(IS_TYPE);
        CASE(EXTRACT_TOKEN);
        CASE(IS_IDENTICAL);
        CASE(NOT_BOOL);
        CASE(ADD_VALUE);
        CASE(SUB_VALUE);
        CASE(MUL_VALUE);
        CASE(TRUEDIV_VALUE);
        CASE(FLOORDIV_VALUE);
        CASE(MOD_VALUE);
        CASE(POW_VALUE);
        CASE(ADD_I64);
        CASE(SUB_I64);
        CASE(MUL_I64);
        CASE(DIV_I64);
        CASE(MOD_I64);
        CASE(AND_I64);
        CASE(OR_I64);
        CASE(XOR_I64);
        CASE(SHL_I64);
        CASE(SHR_I64);
        CASE(NEG_I64);
        CASE(NOT_I64);
        CASE(ADD_F64);
        CASE(SUB_F64);
        CASE(MUL_F64);
        CASE(DIV_F64);
        CASE(FLOORDIV_F64);
        CASE(MOD_F64);
        CASE(POW_F64);
        CASE(NEG_F64);
        CASE(I64_TO_F64);
        CASE(EQ_VALUE);
        CASE(NE_VALUE);
        CASE(LT_VALUE);
        CASE(LE_VALUE);
        CASE(GT_VALUE);
        CASE(GE_VALUE);
        CASE(EQ_I64);
        CASE(NE_I64);
        CASE(LT_I64);
        CASE(LE_I64);
        CASE(GT_I64);
        CASE(GE_I64);
        CASE(EQ_F64);
        CASE(NE_F64);
        CASE(LT_F64);
        CASE(LE_F64);
        CASE(GT_F64);
        CASE(GE_F64);
        CASE(TRUTHY);
        CASE(LOAD_ATTR);
        CASE(STORE_ATTR);
        CASE(LOAD_METHOD);
        CASE(LOAD_SUBSCR);
        CASE(STORE_SUBSCR);
        CASE(GET_ITER);
        CASE(ITER_NEXT);
        CASE(CALL);
        CASE(CALL_NATIVE);
        CASE(CALL_HELPER);
        CASE(BUILD_TUPLE);
        CASE(BUILD_LIST);
        CASE(BUILD_DICT);
        CASE(BUILD_SET);
        CASE(JUMP);
        CASE(BRANCH);
        CASE(SWITCH);
        CASE(SYNC_STATE);
        CASE(GUARDED_REG);
        CASE(STORE_REG);
        CASE(GLOBAL_SLOT);
        CASE(LOAD_SLOT);
        CASE(STORE_SLOT);
        CASE(INLINE_CHECK);
        CASE(CHECK_METHOD);
        CASE(LOAD_FIELD);
        CASE(OBJECT_SLOTS);
        CASE(CHECK_TYPE);
        CASE(CHECK_HEADER);
        CASE(RANGE_MATERIALIZE);
        CASE(UNPACK_CHECK);
        CASE(CONSTRUCT);
        CASE(MATERIALIZE);
        CASE(RANGE_LOAD);
        CASE(RANGE_STORE);
        CASE(RANGE_BOUND);
        CASE(INT_BOUND);
        CASE(ITEM_BOUNDS);
        CASE(RANGE_VAR_SYNC);
        CASE(ITEM_ADDR);
        CASE(ITEM_DATA);
        CASE(ITEM_LENGTH);
        CASE(ITEM_LOAD);
        CASE(ITEM_STORE);
        CASE(FIELD_STORE);
        CASE(FIELD_EPOCH);
        CASE(SLOT_CONST);
        CASE(SPLICE_ENTER);
        CASE(TRUTH);
        CASE(SELECT);
        CASE(DICT_FIND);
        CASE(DICT_NEXT);
        CASE(SAFEPOINT);
        CASE(POLL);
        CASE(RETURN);
        CASE(YIELD);
        CASE(EXIT_INTERPRETER);
        CASE(ERROR);
        case JIT_OP__COUNT: return "<count>";
    }
#undef CASE
    return "<invalid-opcode>";
}

bool jit_opcode_is_terminator(JitOpcode op) {
    switch(op) {
        case JIT_OP_JUMP:
        case JIT_OP_BRANCH:
        case JIT_OP_SWITCH:
        case JIT_OP_RETURN:
        case JIT_OP_YIELD:
        case JIT_OP_EXIT_INTERPRETER:
        case JIT_OP_ERROR: return true;
        default: return false;
    }
}

bool jit_opcode_is_pure(JitOpcode op) {
    return jit_opcode_effects(op) == JIT_EFFECT_NONE && !jit_opcode_is_terminator(op);
}

void jit_region_init(JitRegion* region,
                     JitRegionKind kind,
                     const void* code_object,
                     int32_t entry_ip,
                     int32_t loop_header_ip) {
    memset(region, 0, sizeof(*region));
    region->kind = kind;
    region->code_object = code_object;
    region->entry_ip = entry_ip;
    region->loop_header_ip = loop_header_ip;
    region->entry_block = JIT_INVALID_BLOCK;

    c11_vector__ctor(&region->blocks, sizeof(JitBlock));
    c11_vector__ctor(&region->insts, sizeof(JitInst));
    c11_vector__ctor(&region->values, sizeof(JitValue));
    c11_vector__ctor(&region->operands, sizeof(JitValueId));
    c11_vector__ctor(&region->states, sizeof(JitState));
    c11_vector__ctor(&region->state_values, sizeof(JitValueId));
    c11_vector__ctor(&region->loops, sizeof(JitLoop));
}

void jit_region_destroy(JitRegion* region) {
    if(region->use_scratch) {
        FrontendArena__destroy(&region->scratch);
        memset(region, 0, sizeof(*region));
        return;
    }
    c11__foreach(JitBlock, &region->blocks, block) {
        c11_vector__dtor(&block->insts);
        c11_vector__dtor(&block->predecessors);
        c11_vector__dtor(&block->successors);
    }
    c11__foreach(JitLoop, &region->loops, loop) { c11_vector__dtor(&loop->blocks); }

    c11_vector__dtor(&region->blocks);
    c11_vector__dtor(&region->insts);
    c11_vector__dtor(&region->values);
    c11_vector__dtor(&region->operands);
    c11_vector__dtor(&region->states);
    c11_vector__dtor(&region->state_values);
    c11_vector__dtor(&region->loops);
    memset(region, 0, sizeof(*region));
}

void jit_region_enable_scratch(JitRegion* region) {
    if(region->blocks.data != NULL || region->insts.data != NULL ||
       region->values.data != NULL || region->operands.data != NULL ||
       region->states.data != NULL || region->state_values.data != NULL ||
       region->loops.data != NULL)
        c11__abort("MIR scratch must be enabled before allocating vectors");
    region->use_scratch = true;
}

JitBlockId jit_region_add_block(JitRegion* region, uint32_t frequency, uint32_t flags) {
    JitBlockId id = (JitBlockId)region->blocks.length;
    JitBlock* block = jit_scratch_emplace(region->use_scratch ? &region->scratch : NULL, &region->blocks);
    block->id = id;
    block->frequency = frequency;
    block->flags = flags;
    c11_vector__ctor(&block->insts, sizeof(JitInstId));
    c11_vector__ctor(&block->predecessors, sizeof(JitBlockId));
    c11_vector__ctor(&block->successors, sizeof(JitBlockId));
    if(region->entry_block == JIT_INVALID_BLOCK) {
        region->entry_block = id;
        block->flags |= JIT_BLOCK_ENTRY;
    }
    return id;
}

static JitOperandRange append_values(FrontendArena* arena, c11_vector* vector, const JitValueId* values, uint32_t count) {
    JitOperandRange range = {(uint32_t)vector->length, count};
    if(count != 0) {
        assert(values != NULL);
        jit_scratch_extend(arena, vector, values, (int)count);
    }
    return range;
}

JitStateId jit_region_add_state(JitRegion* region,
                                int32_t bytecode_ip,
                                const JitValueId* locals,
                                uint32_t locals_count,
                                const JitValueId* stack,
                                uint32_t stack_count) {
    JitStateId id = (JitStateId)region->states.length;
    FrontendArena* arena = region->use_scratch ? &region->scratch : NULL;
    JitState* state = jit_scratch_emplace(arena, &region->states);
    state->bytecode_ip = bytecode_ip;
    state->locals = append_values(arena, &region->state_values, locals, locals_count);
    state->stack = append_values(arena, &region->state_values, stack, stack_count);
    state->clone_of = JIT_INVALID_STATE;
    return id;
}

static const JitState* jit_region_state_const(const JitRegion* region, JitStateId id) {
    return c11__at(JitState, &region->states, id);
}

JitStateId jit_region_clone_state(JitRegion* region,
                                  JitStateId source,
                                  const JitValueId* locals,
                                  uint32_t locals_count,
                                  const JitValueId* stack,
                                  uint32_t stack_count) {
    const int32_t pc = jit_region_state_const(region, source)->bytecode_ip;
    const JitStateId id = jit_region_add_state(region, pc, locals, locals_count, stack, stack_count);
    JitState* state = c11__at(JitState, &region->states, id);
    const JitState* from = c11__at(JitState, &region->states, source);
    /* Clones of clones share the original's tables. */
    state->clone_of = from->clone_of != JIT_INVALID_STATE ? from->clone_of : source;
    return id;
}

JitLoopId jit_region_add_loop(JitRegion* region,
                              JitBlockId header,
                              JitBlockId latch,
                              const JitBlockId* blocks,
                              uint32_t block_count,
                              uint32_t depth) {
    JitLoopId id = (JitLoopId)region->loops.length;
    FrontendArena* arena = region->use_scratch ? &region->scratch : NULL;
    JitLoop* loop = jit_scratch_emplace(arena, &region->loops);
    loop->header = header;
    loop->latch = latch;
    loop->depth = depth;
    c11_vector__ctor(&loop->blocks, sizeof(JitBlockId));
    if(block_count != 0) {
        assert(blocks != NULL);
        jit_scratch_extend(arena, &loop->blocks, blocks, (int)block_count);
    }
    return id;
}

JitBlock* jit_region_block(JitRegion* region, JitBlockId id) {
    assert(id < (JitBlockId)region->blocks.length);
    return c11__at(JitBlock, &region->blocks, id);
}

const JitBlock* jit_region_block_const(const JitRegion* region, JitBlockId id) {
    assert(id < (JitBlockId)region->blocks.length);
    return c11__at(JitBlock, &region->blocks, id);
}

JitInst* jit_region_inst(JitRegion* region, JitInstId id) {
    assert(id < (JitInstId)region->insts.length);
    return c11__at(JitInst, &region->insts, id);
}

const JitInst* jit_region_inst_const(const JitRegion* region, JitInstId id) {
    assert(id < (JitInstId)region->insts.length);
    return c11__at(JitInst, &region->insts, id);
}

JitValue* jit_region_value(JitRegion* region, JitValueId id) {
    assert(id < (JitValueId)region->values.length);
    return c11__at(JitValue, &region->values, id);
}

const JitValue* jit_region_value_const(const JitRegion* region, JitValueId id) {
    assert(id < (JitValueId)region->values.length);
    return c11__at(JitValue, &region->values, id);
}

const JitValueId* jit_inst_operands(const JitRegion* region, const JitInst* inst) {
    if(inst->operands.count == 0) return NULL;
    return c11__at(JitValueId, &region->operands, inst->operands.offset);
}

const JitValueId* jit_state_locals(const JitRegion* region, const JitState* state) {
    if(state->locals.count == 0) return NULL;
    return c11__at(JitValueId, &region->state_values, state->locals.offset);
}

const JitValueId* jit_state_stack(const JitRegion* region, const JitState* state) {
    if(state->stack.count == 0) return NULL;
    return c11__at(JitValueId, &region->state_values, state->stack.offset);
}

void jit_builder_init(JitBuilder* builder, JitRegion* region, JitBlockId block) {
    assert(block < (JitBlockId)region->blocks.length);
    builder->region = region;
    builder->block = block;
    builder->source.bytecode_ip = -1;
    builder->source.line = -1;
}

void jit_builder_set_block(JitBuilder* builder, JitBlockId block) {
    assert(block < (JitBlockId)builder->region->blocks.length);
    builder->block = block;
}

void jit_builder_set_source(JitBuilder* builder, int32_t bytecode_ip, int32_t line) {
    builder->source.bytecode_ip = bytecode_ip;
    builder->source.line = line;
}

JitInstId jit_builder_emit(JitBuilder* builder,
                           JitOpcode op,
                           JitTypeInfo result_type,
                           const JitValueId* operands,
                           uint32_t operand_count,
                           JitImmediate imm,
                           uint32_t aux) {
    JitRegion* region = builder->region;
    FrontendArena* arena = region->use_scratch ? &region->scratch : NULL;
    JitBlock* block = jit_region_block(region, builder->block);
    if(block->insts.length != 0) {
        JitInstId last_id = c11_vector__back(JitInstId, &block->insts);
        assert(!jit_opcode_is_terminator(jit_region_inst(region, last_id)->op));
        (void)last_id; /* only read by assert(), which NDEBUG removes */
    }

    JitInstId id = (JitInstId)region->insts.length;
    JitInst* inst = jit_scratch_emplace(arena, &region->insts);
    memset(inst, 0, sizeof(*inst));
    inst->op = op;
    inst->result = JIT_INVALID_VALUE;
    inst->type = result_type;
    inst->operands = append_values(arena, &region->operands, operands, operand_count);
    inst->imm = imm;
    inst->aux = aux;
    inst->effects = jit_opcode_effects(op);
    inst->resume_state = JIT_INVALID_STATE;
    inst->source = builder->source;

    if(result_type.representation != JIT_TYPE_VOID) {
        JitValueId value_id = (JitValueId)region->values.length;
        JitValue* value = jit_scratch_emplace(arena, &region->values);
        value->type = result_type;
        value->def = id;
        value->use_count = 0;
        inst = jit_region_inst(region, id);
        inst->result = value_id;
    }

    jit_scratch_push(JitInstId, arena, &block->insts, id);

    if(inst->effects & JIT_EFFECT_CALL) region->contains_calls = true;
    if(inst->effects & JIT_EFFECT_ALLOCATE) region->contains_allocations = true;

    return id;
}

JitValueId jit_builder_emit_value(JitBuilder* builder,
                                  JitOpcode op,
                                  JitTypeInfo result_type,
                                  const JitValueId* operands,
                                  uint32_t operand_count,
                                  JitImmediate imm,
                                  uint32_t aux) {
    assert(result_type.representation != JIT_TYPE_VOID);
    JitInstId inst = jit_builder_emit(builder, op, result_type, operands, operand_count, imm, aux);
    return jit_region_inst(builder->region, inst)->result;
}

JitValueId jit_builder_const_i64(JitBuilder* builder, int64_t value) {
    JitImmediate imm = jit_imm_zero();
    imm.i64 = value;
    return jit_builder_emit_value(builder,
                                  JIT_OP_CONST_I64,
                                  jit_type_exact(JIT_TYPE_I64, JIT_KNOWN_INT),
                                  NULL,
                                  0,
                                  imm,
                                  0);
}

JitValueId jit_builder_const_f64(JitBuilder* builder, double value) {
    JitImmediate imm = jit_imm_zero();
    imm.f64 = value;
    return jit_builder_emit_value(builder,
                                  JIT_OP_CONST_F64,
                                  jit_type_exact(JIT_TYPE_F64, JIT_KNOWN_FLOAT),
                                  NULL,
                                  0,
                                  imm,
                                  0);
}

JitValueId jit_builder_const_bool(JitBuilder* builder, bool value) {
    JitImmediate imm = jit_imm_zero();
    imm.u32 = value ? 1u : 0u;
    return jit_builder_emit_value(builder,
                                  JIT_OP_CONST_BOOL,
                                  jit_type_exact(JIT_TYPE_BOOL, JIT_KNOWN_BOOL),
                                  NULL,
                                  0,
                                  imm,
                                  0);
}

JitValueId jit_builder_const_none(JitBuilder* builder) {
    return jit_builder_emit_value(builder,
                                  JIT_OP_CONST_NONE,
                                  jit_type_exact(JIT_TYPE_VALUE, JIT_KNOWN_NONE),
                                  NULL,
                                  0,
                                  jit_imm_zero(),
                                  0);
}

JitValueId jit_builder_const_nil(JitBuilder* builder) {
    return jit_builder_emit_value(builder,
                                  JIT_OP_CONST_NIL,
                                  jit_type_exact(JIT_TYPE_VALUE, JIT_KNOWN_NIL),
                                  NULL,
                                  0,
                                  jit_imm_zero(),
                                  0);
}

JitValueId jit_builder_const_ellipsis(JitBuilder* builder) {
    return jit_builder_emit_value(builder,
                                  JIT_OP_CONST_ELLIPSIS,
                                  jit_type_exact(JIT_TYPE_VALUE, JIT_KNOWN_ELLIPSIS),
                                  NULL,
                                  0,
                                  jit_imm_zero(),
                                  0);
}

JitInstId jit_builder_jump(JitBuilder* builder, JitBlockId target) {
    assert(target < (JitBlockId)builder->region->blocks.length);
    return jit_builder_emit(builder,
                            JIT_OP_JUMP,
                            jit_type_unknown(JIT_TYPE_VOID),
                            NULL,
                            0,
                            jit_imm_zero(),
                            target);
}

JitInstId jit_builder_branch(JitBuilder* builder,
                             JitValueId condition,
                             JitBlockId if_true,
                             JitBlockId if_false) {
    assert(if_true < (JitBlockId)builder->region->blocks.length);
    assert(if_false < (JitBlockId)builder->region->blocks.length);
    JitImmediate imm = jit_imm_zero();
    imm.u32 = if_true;
    return jit_builder_emit(builder,
                            JIT_OP_BRANCH,
                            jit_type_unknown(JIT_TYPE_VOID),
                            &condition,
                            1,
                            imm,
                            if_false);
}

JitInstId jit_builder_return(JitBuilder* builder, JitValueId value) {
    return jit_builder_emit(builder,
                            JIT_OP_RETURN,
                            jit_type_unknown(JIT_TYPE_VOID),
                            &value,
                            1,
                            jit_imm_zero(),
                            0);
}

JitInstId jit_builder_exit_interpreter(JitBuilder* builder, JitStateId state) {
    assert(state < (JitStateId)builder->region->states.length);
    return jit_builder_emit(builder,
                            JIT_OP_EXIT_INTERPRETER,
                            jit_type_unknown(JIT_TYPE_VOID),
                            NULL,
                            0,
                            jit_imm_zero(),
                            state);
}

static bool block_has_id(const c11_vector* vector, JitBlockId id) {
    c11__foreach(JitBlockId, vector, item) {
        if(*item == id) return true;
    }
    return false;
}

static void cfg_add_edge(JitRegion* region, JitBlockId from, JitBlockId to) {
    assert(from < (JitBlockId)region->blocks.length);
    assert(to < (JitBlockId)region->blocks.length);
    JitBlock* src = jit_region_block(region, from);
    JitBlock* dst = jit_region_block(region, to);
    FrontendArena* arena = region->use_scratch ? &region->scratch : NULL;
    if(!block_has_id(&src->successors, to)) jit_scratch_push(JitBlockId, arena, &src->successors, to);
    if(!block_has_id(&dst->predecessors, from)) jit_scratch_push(JitBlockId, arena, &dst->predecessors, from);
}

void jit_region_rebuild_cfg(JitRegion* region) {
    c11__foreach(JitBlock, &region->blocks, block) {
        c11_vector__clear(&block->predecessors);
        c11_vector__clear(&block->successors);
    }

    c11__foreach(JitBlock, &region->blocks, block) {
        if(block->insts.length == 0) continue;
        JitInstId id = c11_vector__back(JitInstId, &block->insts);
        JitInst* inst = jit_region_inst(region, id);
        if(inst->removed) continue;
        switch(inst->op) {
            case JIT_OP_JUMP:
                if(inst->aux < (uint32_t)region->blocks.length)
                    cfg_add_edge(region, block->id, inst->aux);
                break;
            case JIT_OP_BRANCH:
                if(inst->imm.u32 < (uint32_t)region->blocks.length)
                    cfg_add_edge(region, block->id, inst->imm.u32);
                if(inst->aux < (uint32_t)region->blocks.length)
                    cfg_add_edge(region, block->id, inst->aux);
                break;
            default: break;
        }
    }
}

void jit_region_recompute_uses(JitRegion* region) {
    c11__foreach(JitValue, &region->values, value) { value->use_count = 0; }

    c11__foreach(JitInst, &region->insts, inst) {
        if(inst->removed) continue;
        const JitValueId* operands = jit_inst_operands(region, inst);
        for(uint32_t i = 0; i < inst->operands.count; i++) {
            if(operands[i] < (JitValueId)region->values.length)
                jit_region_value(region, operands[i])->use_count++;
        }
    }

    c11__foreach(JitState, &region->states, state) {
        const JitValueId* locals = jit_state_locals(region, state);
        const JitValueId* stack = jit_state_stack(region, state);
        for(uint32_t i = 0; i < state->locals.count; i++) {
            if(locals[i] < (JitValueId)region->values.length)
                jit_region_value(region, locals[i])->use_count++;
        }
        for(uint32_t i = 0; i < state->stack.count; i++) {
            if(stack[i] < (JitValueId)region->values.length)
                jit_region_value(region, stack[i])->use_count++;
        }
    }
}

bool jit_region_replace_all_uses(JitRegion* region, JitValueId from, JitValueId to) {
    if(from == to) return false;
    assert(from < (JitValueId)region->values.length);
    assert(to < (JitValueId)region->values.length);
    bool changed = false;

    c11__foreach(JitInst, &region->insts, inst) {
        if(inst->removed) continue;
        JitValueId* operands = inst->operands.count == 0
                                   ? NULL
                                   : c11__at(JitValueId, &region->operands, inst->operands.offset);
        for(uint32_t i = 0; i < inst->operands.count; i++) {
            if(operands[i] == from) {
                operands[i] = to;
                changed = true;
            }
        }
    }

    c11__foreach(JitState, &region->states, state) {
        JitValueId* locals = state->locals.count == 0
                                 ? NULL
                                 : c11__at(JitValueId, &region->state_values, state->locals.offset);
        JitValueId* stack = state->stack.count == 0
                                ? NULL
                                : c11__at(JitValueId, &region->state_values, state->stack.offset);
        for(uint32_t i = 0; i < state->locals.count; i++) {
            if(locals[i] == from) {
                locals[i] = to;
                changed = true;
            }
        }
        for(uint32_t i = 0; i < state->stack.count; i++) {
            if(stack[i] == from) {
                stack[i] = to;
                changed = true;
            }
        }
    }

    if(changed) jit_region_recompute_uses(region);
    return changed;
}

static const char* type_name(JitType type);

static bool verify_fail(char* error, uint32_t error_size, const char* fmt, ...) {
    if(error != NULL && error_size != 0) {
        va_list args;
        va_start(args, fmt);
        vsnprintf(error, error_size, fmt, args);
        va_end(args);
        error[error_size - 1] = '\0';
    }
    return false;
}

static bool verify_structure(const JitRegion* region, char* error, uint32_t error_size) {
    if(region->blocks.length == 0) return verify_fail(error, error_size, "region has no blocks");
    if(region->entry_block >= (JitBlockId)region->blocks.length)
        return verify_fail(error, error_size, "invalid entry block %u", region->entry_block);

    for(int bi = 0; bi < region->blocks.length; bi++) {
        const JitBlock* block = c11__at(JitBlock, &region->blocks, bi);
        if(block->id != (JitBlockId)bi)
            return verify_fail(error, error_size, "block id mismatch at index %d", bi);
        if(block->insts.length == 0)
            return verify_fail(error, error_size, "block B%u is empty", block->id);

        bool seen_terminator = false;
        c11__foreach(JitInstId, &block->insts, inst_id) {
            if(*inst_id >= (JitInstId)region->insts.length)
                return verify_fail(error,
                                   error_size,
                                   "block B%u contains invalid instruction %u",
                                   block->id,
                                   *inst_id);
            const JitInst* inst = c11__at(JitInst, &region->insts, *inst_id);
            if(inst->removed) continue;
            if(seen_terminator)
                return verify_fail(error,
                                   error_size,
                                   "instruction follows terminator in B%u",
                                   block->id);
            seen_terminator = jit_opcode_is_terminator(inst->op);

            if(inst->operands.offset > (uint32_t)region->operands.length ||
               inst->operands.count > (uint32_t)region->operands.length - inst->operands.offset)
                return verify_fail(error, error_size, "invalid operand range in I%u", *inst_id);

            const JitValueId* operands = jit_inst_operands(region, inst);
            for(uint32_t i = 0; i < inst->operands.count; i++) {
                if(operands[i] >= (JitValueId)region->values.length)
                    return verify_fail(error,
                                       error_size,
                                       "I%u references invalid value v%u",
                                       *inst_id,
                                       operands[i]);
            }

            if(inst->result != JIT_INVALID_VALUE) {
                if(inst->result >= (JitValueId)region->values.length)
                    return verify_fail(error, error_size, "I%u has invalid result", *inst_id);
                const JitValue* value = c11__at(JitValue, &region->values, inst->result);
                if(value->def != *inst_id)
                    return verify_fail(error,
                                       error_size,
                                       "v%u definition mismatch",
                                       inst->result);
                if(!jit_type_equal(value->type, inst->type))
                    return verify_fail(error,
                                       error_size,
                                       "v%u type mismatch",
                                       inst->result);
            }

            if(inst->op == JIT_OP_JUMP && inst->aux >= (uint32_t)region->blocks.length)
                return verify_fail(error, error_size, "I%u jumps to invalid block", *inst_id);
            if(inst->op == JIT_OP_BRANCH &&
               (inst->imm.u32 >= (uint32_t)region->blocks.length ||
                inst->aux >= (uint32_t)region->blocks.length))
                return verify_fail(error, error_size, "I%u branches to invalid block", *inst_id);
            if(inst->op == JIT_OP_EXIT_INTERPRETER &&
               inst->aux >= (uint32_t)region->states.length)
                return verify_fail(error, error_size, "I%u has invalid resume state", *inst_id);
            if(inst->resume_state != JIT_INVALID_STATE &&
               inst->resume_state >= (JitStateId)region->states.length)
                return verify_fail(error,
                                   error_size,
                                   "I%u has invalid attached resume state",
                                   *inst_id);
        }

        if(!seen_terminator)
            return verify_fail(error, error_size, "block B%u has no terminator", block->id);
    }

    for(int si = 0; si < region->states.length; si++) {
        const JitState* state = c11__at(JitState, &region->states, si);
        if(state->locals.offset > (uint32_t)region->state_values.length ||
           state->locals.count >
               (uint32_t)region->state_values.length - state->locals.offset)
            return verify_fail(error, error_size, "state S%d has invalid locals", si);
        if(state->stack.offset > (uint32_t)region->state_values.length ||
           state->stack.count > (uint32_t)region->state_values.length - state->stack.offset)
            return verify_fail(error, error_size, "state S%d has invalid stack", si);

        const JitValueId* locals = jit_state_locals(region, state);
        const JitValueId* stack = jit_state_stack(region, state);
        for(uint32_t i = 0; i < state->locals.count; i++) {
            if(locals[i] >= (JitValueId)region->values.length)
                return verify_fail(error, error_size, "state S%d has invalid local value", si);
        }
        for(uint32_t i = 0; i < state->stack.count; i++) {
            if(stack[i] >= (JitValueId)region->values.length)
                return verify_fail(error, error_size, "state S%d has invalid stack value", si);
        }
    }

    if(error != NULL && error_size != 0) error[0] = '\0';
    return true;
}

/*
 * Deep checks (debug builds by default; TINYPY_JIT_VERIFY=1 in any build, =0
 * off): every value used is defined by a live instruction placed in a block,
 * and that definition dominates the use, the region's entries all counted (a
 * virtual root above the entry block and every JIT_BLOCK_ENTRY block: the
 * side entries native code jumps into). A phi's operand is used at the end of
 * the predecessor it comes from (operand i: predecessors[i]); the values of a
 * resume state are used where the instruction it is attached to leaves. A
 * phi is defined on entry to its block wherever it sits (the backend makes it
 * copies on the incoming edges; SCCP leaves constants among phis), and its
 * operands have its representation.
 * Integer constants are exempt from dominance: native code makes them
 * immediates in every block (island_immediates), but for those kept in a
 * register (aux 2, region_divmod_magic). Unreachable blocks are not checked.
 * A failure aborts, naming the phase (the pass that ran last), the block and
 * the value, after the region's dump.
 */
static int jit_verify_mode = -1;

bool jit_region_verify_deep_enabled(void) {
    if(jit_verify_mode < 0) {
        const char* knob = getenv("TINYPY_JIT_VERIFY");
        const bool set = knob != NULL && knob[0] != '\0';
#ifndef NDEBUG
        jit_verify_mode = !set || strcmp(knob, "0") != 0;
#else
        jit_verify_mode = set && strcmp(knob, "0") != 0;
#endif
    }
    return jit_verify_mode != 0;
}

typedef struct VerifyDom {
    uint32_t n;            /* blocks; node n is the virtual root */
    uint32_t* succ_offset; /* n + 2 */
    uint32_t* succ;
    uint32_t* pred_offset; /* n + 2 */
    uint32_t* pred;
    uint32_t* rpo;         /* reachable nodes, root first */
    uint32_t* order;       /* node -> position in rpo, UINT32_MAX unreachable */
    uint32_t* idom;
    uint32_t* pre;         /* dominator tree intervals */
    uint32_t* post;
    uint32_t reachable;
    uint32_t* inst_block;  /* inst -> block, UINT32_MAX when in none */
    uint32_t* inst_index;
} VerifyDom;

static JitInstId verify_terminator(const JitRegion* region, const JitBlock* block) {
    for(int i = block->insts.length - 1; i >= 0; i--) {
        const JitInstId id = c11__getitem(JitInstId, &block->insts, i);
        if(!jit_region_inst_const(region, id)->removed) return id;
    }
    return JIT_INVALID_INST;
}

static uint32_t verify_successors(const JitRegion* region, const JitBlock* block, uint32_t out[2]) {
    const JitInstId id = verify_terminator(region, block);
    if(id == JIT_INVALID_INST) return 0;
    const JitInst* inst = jit_region_inst_const(region, id);
    if(inst->op == JIT_OP_JUMP) {
        out[0] = inst->aux;
        return 1;
    }
    if(inst->op == JIT_OP_BRANCH) {
        out[0] = inst->imm.u32;
        if(inst->aux == inst->imm.u32) return 1;
        out[1] = inst->aux;
        return 2;
    }
    return 0;
}

static bool verify_is_root(const JitRegion* region, uint32_t b) {
    return b == region->entry_block ||
           (jit_region_block_const(region, b)->flags & JIT_BLOCK_ENTRY) != 0;
}

static uint32_t dom_intersect(const VerifyDom* d, uint32_t a, uint32_t b) {
    while(a != b) {
        while(d->order[a] > d->order[b]) a = d->idom[a];
        while(d->order[b] > d->order[a]) b = d->idom[b];
    }
    return a;
}

static bool dom_dominates(const VerifyDom* d, uint32_t a, uint32_t b) {
    return d->pre[a] <= d->pre[b] && d->post[b] <= d->post[a];
}

static void dom_free(VerifyDom* d) {
    free(d->succ_offset);
    free(d->succ);
    free(d->pred_offset);
    free(d->pred);
    free(d->rpo);
    free(d->order);
    free(d->idom);
    free(d->pre);
    free(d->post);
    free(d->inst_block);
    free(d->inst_index);
}

static bool dom_build(const JitRegion* region, VerifyDom* d) {
    const uint32_t n = (uint32_t)region->blocks.length, root = n, nodes = n + 1;
    const uint32_t ninsts = (uint32_t)region->insts.length;
    memset(d, 0, sizeof(*d));
    d->n = n;
    d->succ_offset = calloc(nodes + 1, sizeof(uint32_t));
    d->pred_offset = calloc(nodes + 1, sizeof(uint32_t));
    d->succ = calloc(2 * nodes + 1, sizeof(uint32_t));
    d->pred = calloc(2 * nodes + 1, sizeof(uint32_t));
    d->rpo = calloc(nodes, sizeof(uint32_t));
    d->order = malloc(nodes * sizeof(uint32_t));
    d->idom = malloc(nodes * sizeof(uint32_t));
    d->pre = calloc(nodes, sizeof(uint32_t));
    d->post = calloc(nodes, sizeof(uint32_t));
    d->inst_block = malloc((ninsts + 1) * sizeof(uint32_t));
    d->inst_index = malloc((ninsts + 1) * sizeof(uint32_t));
    uint32_t* stack = malloc(nodes * sizeof(uint32_t));
    uint32_t* cursor = calloc(nodes, sizeof(uint32_t));
    uint32_t* child = calloc(nodes, sizeof(uint32_t));
    uint32_t* sibling = calloc(nodes, sizeof(uint32_t));
    if(!d->succ_offset || !d->pred_offset || !d->succ || !d->pred || !d->rpo || !d->order || !d->idom ||
       !d->pre || !d->post || !d->inst_block || !d->inst_index || !stack || !cursor || !child || !sibling) {
        free(stack);
        free(cursor);
        free(child);
        free(sibling);
        return false;
    }
    /* Edges from the terminators; the root's to every entry. */
    uint32_t count = 0;
    for(uint32_t b = 0; b < nodes; b++) {
        d->succ_offset[b] = count;
        if(b == root) {
            for(uint32_t e = 0; e < n; e++)
                if(verify_is_root(region, e)) d->succ[count++] = e;
            continue;
        }
        uint32_t out[2];
        const uint32_t k = verify_successors(region, jit_region_block_const(region, b), out);
        for(uint32_t i = 0; i < k; i++) d->succ[count++] = out[i];
    }
    d->succ_offset[nodes] = count;
    for(uint32_t e = 0; e < count; e++) d->pred_offset[d->succ[e] + 1]++;
    for(uint32_t b = 0; b < nodes; b++) d->pred_offset[b + 1] += d->pred_offset[b];
    memcpy(cursor, d->pred_offset, nodes * sizeof(uint32_t));
    for(uint32_t b = 0; b < nodes; b++)
        for(uint32_t e = d->succ_offset[b]; e < d->succ_offset[b + 1]; e++) d->pred[cursor[d->succ[e]]++] = b;
    /* Reverse postorder from the root. */
    for(uint32_t b = 0; b < nodes; b++) d->order[b] = UINT32_MAX;
    memset(cursor, 0, nodes * sizeof(uint32_t));
    uint32_t sp = 0, post_count = 0;
    stack[sp++] = root;
    d->order[root] = 0; /* visited mark until numbered */
    uint32_t* postorder = d->rpo; /* filled backwards below */
    while(sp) {
        const uint32_t b = stack[sp - 1];
        const uint32_t e = d->succ_offset[b] + cursor[b];
        if(e < d->succ_offset[b + 1]) {
            cursor[b]++;
            const uint32_t s = d->succ[e];
            if(d->order[s] == UINT32_MAX) {
                d->order[s] = 0;
                stack[sp++] = s;
            }
            continue;
        }
        sp--;
        postorder[post_count++] = b;
    }
    d->reachable = post_count;
    for(uint32_t i = 0; i < post_count / 2; i++) {
        const uint32_t t = postorder[i];
        postorder[i] = postorder[post_count - 1 - i];
        postorder[post_count - 1 - i] = t;
    }
    for(uint32_t i = 0; i < post_count; i++) d->order[d->rpo[i]] = i;
    /* Cooper, Harvey and Kennedy. */
    for(uint32_t b = 0; b < nodes; b++) d->idom[b] = UINT32_MAX;
    d->idom[root] = root;
    for(bool changed = true; changed;) {
        changed = false;
        for(uint32_t i = 1; i < post_count; i++) {
            const uint32_t b = d->rpo[i];
            uint32_t chosen = UINT32_MAX;
            for(uint32_t e = d->pred_offset[b]; e < d->pred_offset[b + 1]; e++) {
                const uint32_t p = d->pred[e];
                if(d->order[p] == UINT32_MAX || d->idom[p] == UINT32_MAX) continue;
                chosen = chosen == UINT32_MAX ? p : dom_intersect(d, p, chosen);
            }
            if(chosen != d->idom[b]) {
                d->idom[b] = chosen;
                changed = true;
            }
        }
    }
    /* The tree's intervals: a dominates b when b's lies inside a's. */
    for(uint32_t i = post_count; i-- > 1;) {
        const uint32_t b = d->rpo[i], p = d->idom[b];
        sibling[b] = child[p];
        child[p] = b + 1;
    }
    uint32_t clock = 0;
    sp = 0;
    stack[sp++] = root;
    d->pre[root] = ++clock;
    memset(cursor, 0, nodes * sizeof(uint32_t));
    for(uint32_t b = 0; b < nodes; b++) cursor[b] = child[b];
    while(sp) {
        const uint32_t b = stack[sp - 1];
        if(cursor[b] == 0) {
            d->post[b] = ++clock;
            sp--;
            continue;
        }
        const uint32_t c = cursor[b] - 1;
        cursor[b] = sibling[c];
        d->pre[c] = ++clock;
        stack[sp++] = c;
    }
    /* Where each live instruction is. */
    for(uint32_t i = 0; i <= ninsts; i++) d->inst_block[i] = UINT32_MAX;
    for(uint32_t b = 0; b < n; b++) {
        const JitBlock* block = jit_region_block_const(region, b);
        for(int i = 0; i < block->insts.length; i++) {
            const JitInstId id = c11__getitem(JitInstId, &block->insts, i);
            if(jit_region_inst_const(region, id)->removed) continue;
            d->inst_block[id] = b;
            d->inst_index[id] = (uint32_t)i;
        }
    }
    free(stack);
    free(cursor);
    free(child);
    free(sibling);
    return true;
}

static bool dom_reachable(const VerifyDom* d, uint32_t b) { return d->order[b] != UINT32_MAX; }

/* The definition of `value` must be live, placed, and before the use at
 * (block, index) on every path from an entry; index UINT32_MAX: the end of
 * the block (a phi operand). */
static bool verify_use(const JitRegion* region, const VerifyDom* d, JitValueId value, uint32_t block,
                       uint32_t index, const char* what, char* error, uint32_t error_size) {
    const JitValue* v = jit_region_value_const(region, value);
    if(v->def >= (JitInstId)region->insts.length)
        return verify_fail(error, error_size, "B%u: %s uses v%u, which has no defining instruction", block, what, value);
    const JitInst* def = jit_region_inst_const(region, v->def);
    if(def->removed || def->result != value)
        return verify_fail(error, error_size, "B%u: %s uses v%u, whose definition I%u was removed", block, what,
                           value, v->def);
    const uint32_t home = d->inst_block[v->def];
    if(home == UINT32_MAX)
        return verify_fail(error, error_size, "B%u: %s uses v%u, defined by I%u (%s), which is in no block", block,
                           what, value, v->def, jit_opcode_name(def->op));
    if((def->op == JIT_OP_CONST_I64 && def->aux != 2u) || def->op == JIT_OP_CONST_BOOL) return true;
    if(home == block) {
        /* A phi is its block's entry value wherever it sits (edge copies). */
        if(index == UINT32_MAX || def->op == JIT_OP_PHI || d->inst_index[v->def] < index) return true;
        return verify_fail(error, error_size, "B%u: %s uses v%u before its definition I%u (%s) in the same block",
                           block, what, value, v->def, jit_opcode_name(def->op));
    }
    if(dom_reachable(d, home) && dom_dominates(d, home, block)) return true;
    /* Name an entry that reaches the use without passing the definition. */
    int entry = -1;
    uint8_t* seen = calloc(d->n + 1, 1);
    uint32_t* work = malloc((d->n + 1) * sizeof(uint32_t));
    for(uint32_t e = d->succ_offset[d->n]; seen != NULL && work != NULL && e < d->succ_offset[d->n + 1] && entry < 0;
        e++) {
        const uint32_t start = d->succ[e];
        if(start == home) continue;
        memset(seen, 0, d->n + 1);
        uint32_t top = 0;
        work[top++] = start;
        seen[start] = 1;
        while(top && entry < 0) {
            const uint32_t x = work[--top];
            if(x == block) entry = (int)start;
            for(uint32_t k = d->succ_offset[x]; k < d->succ_offset[x + 1]; k++) {
                const uint32_t y = d->succ[k];
                if(y != home && !seen[y]) {
                    seen[y] = 1;
                    work[top++] = y;
                }
            }
        }
    }
    free(seen);
    free(work);
    if(entry >= 0)
        return verify_fail(error, error_size,
                           "B%u: %s uses v%u, defined by I%u (%s) in B%u, which does not dominate B%u "
                           "(the entry B%u reaches it without B%u)",
                           block, what, value, v->def, jit_opcode_name(def->op), home, block, (uint32_t)entry, home);
    return verify_fail(error, error_size,
                       "B%u: %s uses v%u, defined by I%u (%s) in B%u, which does not dominate B%u", block, what,
                       value, v->def, jit_opcode_name(def->op), home, block);
}

static bool verify_state_uses(const JitRegion* region, const VerifyDom* d, JitStateId state_id, uint32_t block,
                              uint32_t index, JitInstId at, char* error, uint32_t error_size) {
    const JitState* state = c11__at(JitState, &region->states, state_id);
    const JitValueId* locals = jit_state_locals(region, state);
    const JitValueId* stack = jit_state_stack(region, state);
    char what[128];
    for(uint32_t i = 0; i < state->locals.count; i++) {
        snprintf(what, sizeof(what), "the resume state S%u (pc %d, local %u) of I%u (%s)", state_id,
                 state->bytecode_ip, i, at, jit_opcode_name(jit_region_inst_const(region, at)->op));
        if(!verify_use(region, d, locals[i], block, index, what, error, error_size)) return false;
    }
    for(uint32_t i = 0; i < state->stack.count; i++) {
        snprintf(what, sizeof(what), "the resume state S%u (pc %d, stack %u) of I%u (%s)", state_id,
                 state->bytecode_ip, i, at, jit_opcode_name(jit_region_inst_const(region, at)->op));
        if(!verify_use(region, d, stack[i], block, index, what, error, error_size)) return false;
    }
    return true;
}

static bool verify_deep(const JitRegion* region, char* error, uint32_t error_size) {
    VerifyDom d;
    if(!dom_build(region, &d)) {
        dom_free(&d);
        return true; /* out of memory: nothing checked */
    }
    bool ok = true;
    char what[128];
    for(uint32_t b = 0; b < d.n && ok; b++) {
        const JitBlock* block = jit_region_block_const(region, b);
        /* The stored predecessors (the phis' operand order) are the edges. */
        const uint32_t stored = (uint32_t)block->predecessors.length;
        uint32_t edges = 0;
        for(uint32_t e = d.pred_offset[b]; e < d.pred_offset[b + 1]; e++)
            if(d.pred[e] != d.n) edges++;
        bool same = stored == edges;
        for(uint32_t e = d.pred_offset[b]; e < d.pred_offset[b + 1] && same; e++) {
            if(d.pred[e] == d.n) continue;
            same = block_has_id(&block->predecessors, d.pred[e]);
        }
        if(!same) {
            ok = verify_fail(error, error_size, "B%u: its predecessors (%u) are not its incoming edges (%u)", b,
                             stored, edges);
            break;
        }
        if(!dom_reachable(&d, b)) continue;
        for(int i = 0; i < block->insts.length && ok; i++) {
            const JitInstId id = c11__getitem(JitInstId, &block->insts, i);
            const JitInst* inst = jit_region_inst_const(region, id);
            if(inst->removed) continue;
            const JitValueId* operands = jit_inst_operands(region, inst);
            if(inst->op == JIT_OP_PHI) {
                if(inst->operands.count != stored) {
                    ok = verify_fail(error, error_size, "B%u: phi I%u (v%u) has %u operands for %u predecessors", b,
                                     id, inst->result, inst->operands.count, stored);
                    break;
                }
                for(uint32_t k = 0; k < inst->operands.count && ok; k++) {
                    const JitBlockId from = c11__getitem(JitBlockId, &block->predecessors, (int)k);
                    const JitValue* v = jit_region_value_const(region, operands[k]);
                    if(v->type.representation != inst->type.representation) {
                        ok = verify_fail(error, error_size,
                                         "B%u: phi I%u (v%u, %s) takes v%u (%s) from B%u, of another type", b, id,
                                         inst->result, type_name(inst->type.representation), operands[k],
                                         type_name(v->type.representation), from);
                        break;
                    }
                    if(!dom_reachable(&d, from)) continue;
                    snprintf(what, sizeof(what), "the phi I%u (v%u) of B%u, its operand %u (from here),", id,
                             inst->result, b, k);
                    ok = verify_use(region, &d, operands[k], from, UINT32_MAX, what, error, error_size);
                }
                continue;
            }
            for(uint32_t k = 0; k < inst->operands.count && ok; k++) {
                snprintf(what, sizeof(what), "I%u (%s), operand %u,", id, jit_opcode_name(inst->op), k);
                ok = verify_use(region, &d, operands[k], b, (uint32_t)i, what, error, error_size);
            }
            if(ok && inst->resume_state != JIT_INVALID_STATE)
                ok = verify_state_uses(region, &d, inst->resume_state, b, (uint32_t)i, id, error, error_size);
            if(ok && inst->op == JIT_OP_EXIT_INTERPRETER)
                ok = verify_state_uses(region, &d, inst->aux, b, (uint32_t)i, id, error, error_size);
        }
    }
    dom_free(&d);
    return ok;
}

static void verify_dump_write(const char* text, void* ctx) {
    (void)ctx;
    fputs(text, stderr);
}

bool jit_region_verify_after(const JitRegion* region, const char* phase, char* error, uint32_t error_size) {
    if(!jit_region_verify_deep_enabled()) return verify_structure(region, error, error_size);
    char message[768];
    bool ok = verify_structure(region, message, sizeof(message));
    if(ok) ok = verify_deep(region, message, sizeof(message));
    if(ok) {
        if(error != NULL && error_size != 0) error[0] = '\0';
        return true;
    }
    /* The region's dump between two copies of the message: the first for a
     * reader at the top, the last for one at the tail of the output. */
    fprintf(stderr, "TinyPy JIT verifier: after %s: %s\n", phase != NULL ? phase : "building", message);
    jit_region_dump(region, verify_dump_write, NULL);
    fprintf(stderr, "TinyPy JIT verifier: after %s: %s\n", phase != NULL ? phase : "building", message);
    fflush(stderr);
    abort();
}

bool jit_region_verify(const JitRegion* region, char* error, uint32_t error_size) {
    return jit_region_verify_after(region, NULL, error, error_size);
}

static const char* type_name(JitType type) {
    switch(type) {
        case JIT_TYPE_VOID: return "void";
        case JIT_TYPE_VALUE: return "value";
        case JIT_TYPE_I64: return "i64";
        case JIT_TYPE_F64: return "f64";
        case JIT_TYPE_BOOL: return "bool";
        case JIT_TYPE_PY_TYPE: return "pytype";
        case JIT_TYPE_NAME: return "name";
        case JIT_TYPE_PTR: return "ptr";
        case JIT_TYPE_OBJECT_PTR: return "objptr";
        case JIT_TYPE_VALUE_PTR: return "valueptr";
        case JIT_TYPE_VM_PTR: return "vmptr";
        case JIT_TYPE_FRAME_PTR: return "frameptr";
        case JIT_TYPE_TOKEN: return "token";
    }
    return "?";
}

static void dump_writef(void (*write)(const char*, void*), void* ctx, const char* fmt, ...) {
    char buffer[512];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buffer, sizeof(buffer), fmt, args);
    va_end(args);
    buffer[sizeof(buffer) - 1] = '\0';
    write(buffer, ctx);
}

void jit_region_dump(const JitRegion* region, void (*write)(const char* text, void* ctx), void* ctx) {
    if(write == NULL) return;
    dump_writef(write,
                ctx,
                "region %s entry_ip=%d loop_header=%d blocks=%d values=%d\n",
                region->kind == JIT_REGION_FUNCTION ? "function" : "loop",
                region->entry_ip,
                region->loop_header_ip,
                region->blocks.length,
                region->values.length);

    c11__foreach(JitBlock, &region->blocks, block) {
        dump_writef(write,
                    ctx,
                    "\nB%u freq=%u flags=0x%x preds=[",
                    block->id,
                    block->frequency,
                    block->flags);
        for(int i = 0; i < block->predecessors.length; i++) {
            if(i) write(",", ctx);
            dump_writef(write, ctx, "B%u", c11__getitem(JitBlockId, &block->predecessors, i));
        }
        write("] succs=[", ctx);
        for(int i = 0; i < block->successors.length; i++) {
            if(i) write(",", ctx);
            dump_writef(write, ctx, "B%u", c11__getitem(JitBlockId, &block->successors, i));
        }
        write("]\n", ctx);

        c11__foreach(JitInstId, &block->insts, inst_id) {
            const JitInst* inst = jit_region_inst_const(region, *inst_id);
            if(inst->removed) continue;
            dump_writef(write, ctx, "  I%u: ", *inst_id);
            if(inst->result != JIT_INVALID_VALUE)
                dump_writef(write,
                            ctx,
                            "v%u:%s = ",
                            inst->result,
                            type_name(inst->type.representation));
            dump_writef(write, ctx, "%s", jit_opcode_name(inst->op));

            const JitValueId* operands = jit_inst_operands(region, inst);
            for(uint32_t i = 0; i < inst->operands.count; i++)
                dump_writef(write, ctx, "%s v%u", i == 0 ? "" : ",", operands[i]);

            switch(inst->op) {
                case JIT_OP_CONST_I64: dump_writef(write, ctx, " %lld", (long long)inst->imm.i64); break;
                case JIT_OP_CONST_F64: dump_writef(write, ctx, " %.17g", inst->imm.f64); break;
                case JIT_OP_CONST_BOOL: dump_writef(write, ctx, " %s", inst->imm.u32 ? "true" : "false"); break;
                case JIT_OP_JUMP: dump_writef(write, ctx, " B%u", inst->aux); break;
                case JIT_OP_BRANCH:
                    dump_writef(write, ctx, " ? B%u : B%u", inst->imm.u32, inst->aux);
                    break;
                case JIT_OP_EXIT_INTERPRETER: dump_writef(write, ctx, " S%u", inst->aux); break;
                default: break;
            }
            if(inst->resume_state != JIT_INVALID_STATE)
                dump_writef(write, ctx, " state=S%u", inst->resume_state);
            dump_writef(write,
                        ctx,
                        "  ; bc=%d line=%d effects=0x%x\n",
                        inst->source.bytecode_ip,
                        inst->source.line,
                        inst->effects);
        }
    }
}
