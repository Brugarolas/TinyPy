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
