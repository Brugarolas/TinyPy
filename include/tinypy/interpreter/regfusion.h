#pragma once

#include "tinypy/interpreter/regbytecode.h"

static inline bool reg_fusible_binary(RegBytecode inst, unsigned result) {
    const RegOpcode op = RBC_OP(inst);
    if(op == RBC_ADD_I8 || op == RBC_SUB_I8 || op == RBC_MUL_I8)
        return RBC_B(inst) == result;
    return ((op >= RBC_ADD && op <= RBC_MUL) || (op >= RBC_ADD_INT && op <= RBC_MUL_NUM)) &&
           (RBC_B(inst) == result || RBC_C(inst) == result);
}

static inline bool reg_fusible_subscr_binary(RegBytecode inst, unsigned result) {
    const RegOpcode op = RBC_OP(inst);
    return reg_fusible_binary(inst, result) ||
           (op >= RBC_TRUEDIV && op <= RBC_MATMUL &&
            (RBC_B(inst) == result || RBC_C(inst) == result));
}

static inline int reg_subscr_binary_offset(const RegBytecode* code, int length, int pc,
                                            unsigned result) {
    if(pc >= length) return -1;
    if(reg_fusible_subscr_binary(code[pc], result)) return 0;
    if(pc + 1 >= length || RBC_A(code[pc]) == result) return -1;
    switch(RBC_OP(code[pc])) {
        case RBC_MOVE: case RBC_LOAD_I16: case RBC_LOAD_CONST:
            return reg_fusible_subscr_binary(code[pc + 1], result) ? 1 : -1;
        default: return -1;
    }
}

static inline bool reg_fusible_commit(RegBytecode inst, unsigned result) {
    switch(RBC_OP(inst)) {
        case RBC_STORE_ATTR: case RBC_STORE_ATTR_IC: case RBC_STORE_SUBSCR:
            return RBC_A(inst) == result;
        case RBC_LIST_APPEND:
            return RBC_B(inst) == result;
        case RBC_DICT_ADD:
            return RBC_B(inst) == result || RBC_C(inst) == result;
        default: return false;
    }
}

static inline int reg_commit_offset(const RegBytecode* code, int length, int pc, unsigned result) {
    if(pc >= length) return -1;
    if(reg_fusible_commit(code[pc], result)) return 0;
    if(pc + 1 < length && RBC_OP(code[pc]) == RBC_MOVE &&
       (RBC_OP(code[pc + 1]) == RBC_STORE_ATTR || RBC_OP(code[pc + 1]) == RBC_STORE_ATTR_IC) &&
       RBC_A(code[pc]) == RBC_A(code[pc + 1]) + 1u &&
       reg_fusible_commit(code[pc + 1], result))
        return 1;
    return -1;
}

static inline bool reg_binary_feeds_commit(const RegBytecode* code, int length, int pc) {
    const RegOpcode op = RBC_OP(code[pc]);
    return (op == RBC_ADD_I8 || op == RBC_SUB_I8 || op == RBC_MUL_I8) &&
           reg_commit_offset(code, length, pc + 1, RBC_A(code[pc])) >= 0;
}

static inline bool reg_fusible_branch(RegBytecode inst, unsigned result) {
    const RegOpcode op = RBC_OP(inst);
    return (op == RBC_JUMP_IF_TRUE || op == RBC_JUMP_IF_FALSE) && RBC_A(inst) == result;
}

/*
 * RegCode::fusion: which interpreter superinstruction an instruction may form
 * with the ones after it. Fusibility depends only on opcodes and registers,
 * which quickening never changes in a way that creates a new pattern, so it is
 * decided once (RegCode__prepare_runtime) instead of by every execution of the
 * hot handlers; those test this byte and run their fused path only when set.
 */
enum {
    REG_FUSE_NONE = 0,
    REG_FUSE_CALL = 1,   /* LOAD_GLOBAL/LOAD_NONLOCAL + LOAD_NIL + CALL, LOAD_METHOD + CALL */
    REG_FUSE_OP = 2,     /* LOAD_ATTR/LOAD_SUBSCR + arithmetic */
    REG_FUSE_BRANCH = 3, /* LOAD_ATTR/LOAD_SUBSCR + conditional jump */
    REG_FUSE_COMMIT = 4, /* ADD/SUB/MUL_I8 + the store of its result */
};

static inline uint8_t reg_fusion_hint(const RegBytecode* code, int length, int pc) {
    const RegBytecode inst = code[pc];
    const unsigned A = RBC_A(inst);
    const int next = pc + 1;
    switch(RBC_OP(inst)) {
        case RBC_LOAD_GLOBAL: case RBC_LOAD_GLOBAL_IC: case RBC_LOAD_GLOBAL_CALL_IC:
        case RBC_LOAD_NONLOCAL: case RBC_LOAD_NONLOCAL_IC: case RBC_LOAD_NONLOCAL_CALL_IC:
            if(next + 1 < length && RBC_OP(code[next]) == RBC_LOAD_NIL && RBC_A(code[next]) == A + 1u &&
               (RBC_OP(code[next + 1]) == RBC_CALL || RBC_OP(code[next + 1]) == RBC_CALL_IC) &&
               RBC_A(code[next + 1]) == A)
                return REG_FUSE_CALL;
            return REG_FUSE_NONE;
        case RBC_LOAD_METHOD: case RBC_LOAD_METHOD_IC: case RBC_LOAD_METHOD_CALL_IC:
            if(next < length && (RBC_OP(code[next]) == RBC_CALL || RBC_OP(code[next]) == RBC_CALL_IC) &&
               RBC_A(code[next]) == A)
                return REG_FUSE_CALL;
            return REG_FUSE_NONE;
        case RBC_LOAD_ATTR: case RBC_LOAD_ATTR_IC: case RBC_LOAD_ATTR_OP_IC: case RBC_LOAD_ATTR_BRANCH_IC:
            if(next >= length) return REG_FUSE_NONE;
            if(reg_fusible_binary(code[next], A) && !reg_binary_feeds_commit(code, length, next))
                return REG_FUSE_OP;
            return reg_fusible_branch(code[next], A) ? REG_FUSE_BRANCH : REG_FUSE_NONE;
        case RBC_LOAD_SUBSCR: case RBC_LOAD_SUBSCR_OP: case RBC_LOAD_SUBSCR_BRANCH: {
            if(next >= length) return REG_FUSE_NONE;
            const int offset = reg_subscr_binary_offset(code, length, next, A);
            if(offset >= 0 && !reg_binary_feeds_commit(code, length, next + offset)) return REG_FUSE_OP;
            return reg_fusible_branch(code[next], A) ? REG_FUSE_BRANCH : REG_FUSE_NONE;
        }
        case RBC_ADD_I8: case RBC_SUB_I8: case RBC_MUL_I8:
        case RBC_ADD_I8_COMMIT: case RBC_SUB_I8_COMMIT: case RBC_MUL_I8_COMMIT:
            return reg_commit_offset(code, length, next, A) >= 0 ? REG_FUSE_COMMIT : REG_FUSE_NONE;
        default: return REG_FUSE_NONE;
    }
}
