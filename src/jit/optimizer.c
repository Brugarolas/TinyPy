#include "tinypy/jit/optimizer.h"
#include "tinypy/jit/scratch.h"

#include <assert.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

static bool safe_add_i64(int64_t a, int64_t b, int64_t* out) {
#if defined(__GNUC__) || defined(__clang__)
    return !__builtin_add_overflow(a, b, out);
#else
    if((b > 0 && a > INT64_MAX - b) || (b < 0 && a < INT64_MIN - b)) return false;
    *out = a + b;
    return true;
#endif
}

static bool safe_sub_i64(int64_t a, int64_t b, int64_t* out) {
#if defined(__GNUC__) || defined(__clang__)
    return !__builtin_sub_overflow(a, b, out);
#else
    if((b < 0 && a > INT64_MAX + b) || (b > 0 && a < INT64_MIN + b)) return false;
    *out = a - b;
    return true;
#endif
}

static bool safe_mul_i64(int64_t a, int64_t b, int64_t* out) {
#if defined(__GNUC__) || defined(__clang__)
    return !__builtin_mul_overflow(a, b, out);
#else
    if(a == 0 || b == 0) {
        *out = 0;
        return true;
    }
    if(a == -1 && b == INT64_MIN) return false;
    if(b == -1 && a == INT64_MIN) return false;
    if(a > 0) {
        if(b > 0) {
            if(a > INT64_MAX / b) return false;
        } else if(b < INT64_MIN / a) {
            return false;
        }
    } else {
        if(b > 0) {
            if(a < INT64_MIN / b) return false;
        } else if(a != 0 && b < INT64_MAX / a) {
            return false;
        }
    }
    *out = a * b;
    return true;
#endif
}

static const JitInst* defining_inst(const JitRegion* region, JitValueId value) {
    if(value >= (JitValueId)region->values.length) return NULL;
    const JitValue* v = jit_region_value_const(region, value);
    if(v->def >= (JitInstId)region->insts.length) return NULL;
    const JitInst* inst = jit_region_inst_const(region, v->def);
    return inst->removed ? NULL : inst;
}

static bool const_i64(const JitRegion* region, JitValueId value, int64_t* out) {
    const JitInst* inst = defining_inst(region, value);
    if(inst == NULL || inst->op != JIT_OP_CONST_I64) return false;
    *out = inst->imm.i64;
    return true;
}

static bool const_f64(const JitRegion* region, JitValueId value, double* out) {
    const JitInst* inst = defining_inst(region, value);
    if(inst == NULL || inst->op != JIT_OP_CONST_F64) return false;
    *out = inst->imm.f64;
    return true;
}

static bool const_bool(const JitRegion* region, JitValueId value, bool* out) {
    const JitInst* inst = defining_inst(region, value);
    if(inst == NULL || inst->op != JIT_OP_CONST_BOOL) return false;
    *out = inst->imm.u32 != 0;
    return true;
}

static void make_const_i64(JitRegion* region, JitInst* inst, int64_t value) {
    inst->op = JIT_OP_CONST_I64;
    inst->type = jit_type_exact(JIT_TYPE_I64, JIT_KNOWN_INT);
    inst->operands.count = 0;
    inst->imm.i64 = value;
    inst->aux = 0;
    inst->effects = JIT_EFFECT_NONE;
    jit_region_value(region, inst->result)->type = inst->type;
}

static void make_const_f64(JitRegion* region, JitInst* inst, double value) {
    inst->op = JIT_OP_CONST_F64;
    inst->type = jit_type_exact(JIT_TYPE_F64, JIT_KNOWN_FLOAT);
    inst->operands.count = 0;
    inst->imm.f64 = value;
    inst->aux = 0;
    inst->effects = JIT_EFFECT_NONE;
    jit_region_value(region, inst->result)->type = inst->type;
}

static void make_const_bool(JitRegion* region, JitInst* inst, bool value) {
    inst->op = JIT_OP_CONST_BOOL;
    inst->type = jit_type_exact(JIT_TYPE_BOOL, JIT_KNOWN_BOOL);
    inst->operands.count = 0;
    inst->imm.u32 = value ? 1u : 0u;
    inst->aux = 0;
    inst->effects = JIT_EFFECT_NONE;
    jit_region_value(region, inst->result)->type = inst->type;
}

static bool replace_and_remove(JitRegion* region, JitInst* inst, JitValueId replacement) {
    if(inst->result == JIT_INVALID_VALUE) return false;
    JitValueId old = inst->result;
    bool changed = jit_region_replace_all_uses(region, old, replacement);
    inst->removed = true;
    inst->op = JIT_OP_NOP;
    inst->operands.count = 0;
    inst->effects = JIT_EFFECT_NONE;
    return changed || old != replacement;
}

void jit_optimizer_init(JitOptimizer* optimizer) {
    c11_vector__ctor(&optimizer->passes, sizeof(JitOptimizationPass));
#ifndef NDEBUG
    optimizer->verify_after_each_pass = true;
#else
    optimizer->verify_after_each_pass = false;
#endif
    optimizer->max_rounds = 2;
}

void jit_optimizer_destroy(JitOptimizer* optimizer) {
    c11_vector__dtor(&optimizer->passes);
    memset(optimizer, 0, sizeof(*optimizer));
}

void jit_optimizer_add(JitOptimizer* optimizer, const char* name, JitOptimizationFn run) {
    assert(name != NULL);
    assert(run != NULL);
    JitOptimizationPass pass = {name, run};
    c11_vector__push(JitOptimizationPass, &optimizer->passes, pass);
}

static const JitOptimizationPass default_pipeline[] = {
    {"canonicalize", jit_opt_canonicalize},
    {"type-propagation", jit_opt_type_propagation},
    {"constant-fold", jit_opt_constant_fold},
    {"peephole", jit_opt_peephole},
    {"integer-ranges", jit_opt_integer_ranges},
    {"conditional-constants", jit_opt_conditional_constants},
    {"phi-simplify", jit_opt_phi_simplify},
    {"gvn", jit_opt_gvn},
    {"licm", jit_opt_licm},
    {"redundant-guards", jit_opt_redundant_guards},
    {"load-forwarding", jit_opt_load_forwarding},
    {"branch-fold", jit_opt_branch_fold},
    {"cfg-cleanup", jit_opt_cfg_cleanup},
    {"dce", jit_opt_dce},
};

void jit_optimizer_add_default_pipeline(JitOptimizer* optimizer) {
    for(size_t i = 0; i < sizeof(default_pipeline) / sizeof(default_pipeline[0]); i++)
        jit_optimizer_add(optimizer, default_pipeline[i].name, default_pipeline[i].run);
}

static bool optimizer_run(const JitOptimizationPass* passes, int pass_count, bool verify_after_each_pass,
                          uint32_t max_rounds, JitRegion* region, char* error, uint32_t error_size) {
    if(!jit_region_verify(region, error, error_size)) return false;

    if(max_rounds == 0) max_rounds = 1;
    for(uint32_t round = 0; round < max_rounds; round++) {
        bool round_changed = false;
        for(int i = 0; i < pass_count; i++) {
            const JitOptimizationPass* pass = &passes[i];
            bool changed = pass->run(region);
            round_changed |= changed;
            if(verify_after_each_pass) {
                jit_region_rebuild_cfg(region);
                jit_region_recompute_uses(region);
                if(!jit_region_verify(region, error, error_size)) {
                    if(error != NULL && error_size > 32) {
                        char original[256];
                        strncpy(original, error, sizeof(original) - 1);
                        original[sizeof(original) - 1] = '\0';
                        snprintf(error, error_size, "after %s: %s", pass->name, original);
                        error[error_size - 1] = '\0';
                    }
                    return false;
                }
            }
        }
        if(!round_changed) break;
    }

    jit_region_rebuild_cfg(region);
    jit_region_recompute_uses(region);
    return jit_region_verify(region, error, error_size);
}

bool jit_optimizer_run(JitOptimizer* optimizer, JitRegion* region, char* error, uint32_t error_size) {
    return optimizer_run(optimizer->passes.data, optimizer->passes.length, optimizer->verify_after_each_pass,
                         optimizer->max_rounds, region, error, error_size);
}

bool jit_optimizer_run_default(JitRegion* region, char* error, uint32_t error_size) {
    JitOptimizer optimizer;
    jit_optimizer_init(&optimizer);
    return optimizer_run(default_pipeline, (int)(sizeof(default_pipeline) / sizeof(default_pipeline[0])),
                         optimizer.verify_after_each_pass, optimizer.max_rounds, region, error, error_size);
}

bool jit_opt_canonicalize(JitRegion* region) {
    bool changed = false;
    c11__foreach(JitInst, &region->insts, inst) {
        if(inst->removed) continue;
        if(inst->op == JIT_OP_BRANCH && inst->imm.u32 == inst->aux) {
            inst->op = JIT_OP_JUMP;
            inst->operands.count = 0;
            inst->aux = inst->imm.u32;
            inst->imm.u64 = 0;
            inst->effects = JIT_EFFECT_NONE;
            changed = true;
        }
    }
    if(changed) jit_region_rebuild_cfg(region);
    return changed;
}

static JitTypeInfo merge_type(JitTypeInfo a, JitTypeInfo b) {
    if(jit_type_equal(a, b)) return a;

    JitTypeInfo out = jit_type_value();
    if(a.representation == b.representation) out.representation = a.representation;
    if(a.known_type == b.known_type) out.known_type = a.known_type;
    out.exact = a.exact && b.exact && a.known_type == b.known_type;
    out.nullable = a.nullable || b.nullable;
    return out;
}

bool jit_opt_type_propagation(JitRegion* region) {
    bool any_changed = false;
    bool changed;
    uint32_t iterations = 0;

    do {
        changed = false;
        c11__foreach(JitInst, &region->insts, inst) {
            if(inst->removed || inst->result == JIT_INVALID_VALUE) continue;
            JitTypeInfo next = inst->type;
            const JitValueId* ops = jit_inst_operands(region, inst);

            switch(inst->op) {
                case JIT_OP_CONST_NONE:
                    next = jit_type_exact(JIT_TYPE_VALUE, JIT_KNOWN_NONE);
                    break;
                case JIT_OP_CONST_NIL:
                    next = jit_type_exact(JIT_TYPE_VALUE, JIT_KNOWN_NIL);
                    break;
                case JIT_OP_CONST_ELLIPSIS:
                    next = jit_type_exact(JIT_TYPE_VALUE, JIT_KNOWN_ELLIPSIS);
                    break;
                case JIT_OP_CONST_BOOL:
                    next = jit_type_exact(JIT_TYPE_BOOL, JIT_KNOWN_BOOL);
                    break;
                case JIT_OP_CONST_I64:
                    next = jit_type_exact(JIT_TYPE_I64, JIT_KNOWN_INT);
                    break;
                case JIT_OP_CONST_F64:
                    next = jit_type_exact(JIT_TYPE_F64, JIT_KNOWN_FLOAT);
                    break;
                case JIT_OP_LOAD_LOCAL:
                    if(inst->operands.count == 1 && ops[0] != JIT_INVALID_VALUE &&
                       ops[0] < (JitValueId)region->values.length)
                        next = c11__getitem(JitValue, &region->values, ops[0]).type;
                    break;
                case JIT_OP_BOX_I64:
                    next = jit_type_exact(JIT_TYPE_VALUE, JIT_KNOWN_INT);
                    break;
                case JIT_OP_BOX_F64:
                    next = jit_type_exact(JIT_TYPE_VALUE, JIT_KNOWN_FLOAT);
                    break;
                case JIT_OP_BOX_BOOL:
                    next = jit_type_exact(JIT_TYPE_VALUE, JIT_KNOWN_BOOL);
                    break;
                case JIT_OP_UNBOX_I64:
                    next = jit_type_exact(JIT_TYPE_I64, JIT_KNOWN_INT);
                    break;
                case JIT_OP_UNBOX_F64:
                    next = jit_type_exact(JIT_TYPE_F64, JIT_KNOWN_FLOAT);
                    break;
                case JIT_OP_UNBOX_BOOL:
                case JIT_OP_IS_TYPE:
                case JIT_OP_TRUTHY:
                case JIT_OP_IS_IDENTICAL:
                case JIT_OP_NOT_BOOL:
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
                    next = jit_type_exact(JIT_TYPE_BOOL, JIT_KNOWN_BOOL);
                    break;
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
                    next = jit_type_exact(JIT_TYPE_I64, JIT_KNOWN_INT);
                    break;
                case JIT_OP_ADD_F64:
                case JIT_OP_SUB_F64:
                case JIT_OP_MUL_F64:
                case JIT_OP_DIV_F64:
                case JIT_OP_FLOORDIV_F64:
                case JIT_OP_MOD_F64:
                case JIT_OP_NEG_F64:
                case JIT_OP_I64_TO_F64:
                    next = jit_type_exact(JIT_TYPE_F64, JIT_KNOWN_FLOAT);
                    break;
                case JIT_OP_PHI:
                    if(inst->operands.count != 0) {
                        next = jit_region_value_const(region, ops[0])->type;
                        for(uint32_t i = 1; i < inst->operands.count; i++)
                            next = merge_type(next, jit_region_value_const(region, ops[i])->type);
                    }
                    break;
                default: break;
            }

            JitValue* value = jit_region_value(region, inst->result);
            if(!jit_type_equal(value->type, next)) {
                value->type = next;
                inst->type = next;
                changed = true;
                any_changed = true;
            }
        }
        iterations++;
    } while(changed && iterations < 8);

    return any_changed;
}

bool jit_opt_constant_fold(JitRegion* region) {
    bool changed = false;
    c11__foreach(JitInst, &region->insts, inst) {
        if(inst->removed || inst->result == JIT_INVALID_VALUE) continue;
        const JitValueId* ops = jit_inst_operands(region, inst);
        if(inst->operands.count == 2) {
            int64_t ai, bi, ri;
            double af, bf;
            bool folded = false;

            if(const_i64(region, ops[0], &ai) && const_i64(region, ops[1], &bi)) {
                switch(inst->op) {
                    case JIT_OP_ADD_I64:
                        if(safe_add_i64(ai, bi, &ri)) {
                            make_const_i64(region, inst, ri);
                            folded = true;
                        }
                        break;
                    case JIT_OP_SUB_I64:
                        if(safe_sub_i64(ai, bi, &ri)) {
                            make_const_i64(region, inst, ri);
                            folded = true;
                        }
                        break;
                    case JIT_OP_MUL_I64:
                        if(safe_mul_i64(ai, bi, &ri)) {
                            make_const_i64(region, inst, ri);
                            folded = true;
                        }
                        break;
                    case JIT_OP_DIV_I64:
                        if(bi != 0 && !(ai == INT64_MIN && bi == -1)) {
                            int64_t q = ai / bi;
                            if(ai % bi != 0 && ((ai < 0) != (bi < 0))) q--;
                            make_const_i64(region, inst, q);
                            folded = true;
                        }
                        break;
                    case JIT_OP_MOD_I64:
                        if(bi != 0 && !(ai == INT64_MIN && bi == -1)) {
                            int64_t r = ai % bi;
                            if(r != 0 && ((ai < 0) != (bi < 0))) r += bi;
                            make_const_i64(region, inst, r);
                            folded = true;
                        }
                        break;
                    case JIT_OP_AND_I64: make_const_i64(region, inst, ai & bi); folded = true; break;
                    case JIT_OP_OR_I64: make_const_i64(region, inst, ai | bi); folded = true; break;
                    case JIT_OP_XOR_I64: make_const_i64(region, inst, ai ^ bi); folded = true; break;
                    case JIT_OP_EQ_I64: make_const_bool(region, inst, ai == bi); folded = true; break;
                    case JIT_OP_NE_I64: make_const_bool(region, inst, ai != bi); folded = true; break;
                    case JIT_OP_LT_I64: make_const_bool(region, inst, ai < bi); folded = true; break;
                    case JIT_OP_LE_I64: make_const_bool(region, inst, ai <= bi); folded = true; break;
                    case JIT_OP_GT_I64: make_const_bool(region, inst, ai > bi); folded = true; break;
                    case JIT_OP_GE_I64: make_const_bool(region, inst, ai >= bi); folded = true; break;
                    default: break;
                }
            } else if(const_f64(region, ops[0], &af) && const_f64(region, ops[1], &bf)) {
                switch(inst->op) {
                    case JIT_OP_ADD_F64: make_const_f64(region, inst, af + bf); folded = true; break;
                    case JIT_OP_SUB_F64: make_const_f64(region, inst, af - bf); folded = true; break;
                    case JIT_OP_MUL_F64: make_const_f64(region, inst, af * bf); folded = true; break;
                    case JIT_OP_DIV_F64:
                        if(bf != 0.0) {
                            make_const_f64(region, inst, af / bf);
                            folded = true;
                        }
                        break;
                    case JIT_OP_EQ_F64: make_const_bool(region, inst, af == bf); folded = true; break;
                    case JIT_OP_NE_F64: make_const_bool(region, inst, af != bf); folded = true; break;
                    case JIT_OP_LT_F64: make_const_bool(region, inst, af < bf); folded = true; break;
                    case JIT_OP_LE_F64: make_const_bool(region, inst, af <= bf); folded = true; break;
                    case JIT_OP_GT_F64: make_const_bool(region, inst, af > bf); folded = true; break;
                    case JIT_OP_GE_F64: make_const_bool(region, inst, af >= bf); folded = true; break;
                    default: break;
                }
            }
            changed |= folded;
        } else if(inst->operands.count == 1) {
            int64_t ai;
            double af;
            if(const_i64(region, ops[0], &ai)) {
                if(inst->op == JIT_OP_NEG_I64 && ai != INT64_MIN) {
                    make_const_i64(region, inst, -ai);
                    changed = true;
                } else if(inst->op == JIT_OP_I64_TO_F64) {
                    make_const_f64(region, inst, (double)ai);
                    changed = true;
                } else if(inst->op == JIT_OP_NOT_I64) {
                    make_const_i64(region, inst, ~ai);
                    changed = true;
                }
            } else if(const_f64(region, ops[0], &af) && inst->op == JIT_OP_NEG_F64) {
                make_const_f64(region, inst, -af);
                changed = true;
            }
        }
    }
    if(changed) jit_region_recompute_uses(region);
    return changed;
}

bool jit_opt_peephole(JitRegion* region) {
    bool changed = false;
    c11__foreach(JitInst, &region->insts, inst) {
        if(inst->removed || inst->result == JIT_INVALID_VALUE || inst->operands.count != 2) continue;
        const JitValueId* ops = jit_inst_operands(region, inst);
        int64_t rhs;
        if(!const_i64(region, ops[1], &rhs)) continue;

        switch(inst->op) {
            case JIT_OP_ADD_I64:
            case JIT_OP_SUB_I64:
            case JIT_OP_OR_I64:
            case JIT_OP_XOR_I64:
                if(rhs == 0) changed |= replace_and_remove(region, inst, ops[0]);
                break;
            case JIT_OP_MUL_I64:
                if(rhs == 1) changed |= replace_and_remove(region, inst, ops[0]);
                else if(rhs == 0 && inst->effects == JIT_EFFECT_NONE)
                    changed |= replace_and_remove(region, inst, ops[1]);
                break;
            case JIT_OP_AND_I64:
                if(rhs == -1) changed |= replace_and_remove(region, inst, ops[0]);
                else if(rhs == 0 && inst->effects == JIT_EFFECT_NONE)
                    changed |= replace_and_remove(region, inst, ops[1]);
                break;
            case JIT_OP_MOD_I64:
                if(rhs == 1 && inst->effects == JIT_EFFECT_NONE) {
                    JitValueId* operands = c11__at(JitValueId, &region->operands, inst->operands.offset);
                    operands[1] = operands[0];
                    inst->op = JIT_OP_SUB_I64;
                    changed = true;
                }
                break;
            default: break;
        }
    }
    return changed;
}

bool jit_opt_integer_ranges(JitRegion* region) {
    bool changed = false;
    c11__foreach(JitInst, &region->insts, inst) {
        if(inst->removed || inst->result == JIT_INVALID_VALUE || inst->operands.count != 2 ||
           inst->effects != JIT_EFFECT_NONE)
            continue;
        const JitValueId* ops = jit_inst_operands(region, inst);
        const JitInst* masked = defining_inst(region, ops[0]);
        int64_t bound, mask;
        if(masked == NULL || masked->op != JIT_OP_AND_I64 || masked->operands.count != 2 ||
           masked->effects != JIT_EFFECT_NONE ||
           !const_i64(region, ops[1], &bound))
            continue;
        const JitValueId* masked_ops = jit_inst_operands(region, masked);
        if(!const_i64(region, masked_ops[1], &mask) || mask < 0) continue;

        bool known = true, result = false;
        switch(inst->op) {
            case JIT_OP_LT_I64:
                if(bound <= 0) result = false;
                else if(bound > mask) result = true;
                else known = false;
                break;
            case JIT_OP_LE_I64:
                if(bound < 0) result = false;
                else if(bound >= mask) result = true;
                else known = false;
                break;
            case JIT_OP_GT_I64:
                if(bound < 0) result = true;
                else if(bound >= mask) result = false;
                else known = false;
                break;
            case JIT_OP_GE_I64:
                if(bound <= 0) result = true;
                else if(bound > mask) result = false;
                else known = false;
                break;
            case JIT_OP_EQ_I64:
            case JIT_OP_NE_I64:
                if(bound < 0 || (bound & ~mask) != 0)
                    result = inst->op == JIT_OP_NE_I64;
                else known = false;
                break;
            default:
                known = false;
                break;
        }
        if(known) {
            make_const_bool(region, inst, result);
            changed = true;
        }
    }
    if(changed) jit_region_recompute_uses(region);
    return changed;
}

bool jit_opt_phi_simplify(JitRegion* region) {
    bool changed = false;
    c11__foreach(JitInst, &region->insts, inst) {
        if(inst->removed || inst->op != JIT_OP_PHI || inst->result == JIT_INVALID_VALUE ||
           inst->operands.count == 0)
            continue;
        const JitValueId* ops = jit_inst_operands(region, inst);
        JitValueId candidate = JIT_INVALID_VALUE;
        bool same = true;
        for(uint32_t i = 0; i < inst->operands.count; i++) {
            if(ops[i] == inst->result) continue;
            if(candidate == JIT_INVALID_VALUE)
                candidate = ops[i];
            else if(ops[i] != candidate) {
                same = false;
                break;
            }
        }
        if(same && candidate != JIT_INVALID_VALUE)
            changed |= replace_and_remove(region, inst, candidate);
    }
    return changed;
}

static bool same_expression(const JitRegion* region, const JitInst* a, const JitInst* b) {
    if(a->op != b->op || a->operands.count != b->operands.count || a->aux != b->aux ||
       !jit_type_equal(a->type, b->type))
        return false;
    if(memcmp(&a->imm, &b->imm, sizeof(a->imm)) != 0) return false;
    const JitValueId* ao = jit_inst_operands(region, a);
    const JitValueId* bo = jit_inst_operands(region, b);
    for(uint32_t i = 0; i < a->operands.count; i++) {
        if(ao[i] != bo[i]) return false;
    }
    return true;
}

#define JIT_OPT_MAX_BLOCKS 256
#define JIT_OPT_DOM_WORDS (JIT_OPT_MAX_BLOCKS / 64)
#define JIT_OPT_MAX_LICM_INSTS 2048
#define JIT_OPT_MAX_SCCP_VALUES 2048

typedef struct JitOptFlow {
    bool reachable[JIT_OPT_MAX_BLOCKS];
    bool root[JIT_OPT_MAX_BLOCKS];
    uint64_t dom[JIT_OPT_MAX_BLOCKS][JIT_OPT_DOM_WORDS];
} JitOptFlow;

static bool opt_dominates(const JitOptFlow* flow, JitBlockId a, JitBlockId b) {
    return (flow->dom[b][a / 64] & (UINT64_C(1) << (a % 64))) != 0;
}

static bool opt_flow_init(const JitRegion* region, JitOptFlow* flow) {
    if(region->blocks.length > JIT_OPT_MAX_BLOCKS) return false;
    memset(flow, 0, sizeof(*flow));
    for(int i = 0; i < region->blocks.length; i++) {
        const JitBlock* block = jit_region_block_const(region, (JitBlockId)i);
        flow->root[i] = block->id == region->entry_block ||
                        (block->flags & JIT_BLOCK_ENTRY) != 0 || block->predecessors.length == 0;
        flow->reachable[i] = flow->root[i];
    }
    bool changed;
    do {
        changed = false;
        for(int i = 0; i < region->blocks.length; i++) {
            if(!flow->reachable[i]) continue;
            const JitBlock* block = jit_region_block_const(region, (JitBlockId)i);
            c11__foreach(JitBlockId, &block->successors, successor) {
                if(!flow->reachable[*successor]) {
                    flow->reachable[*successor] = true;
                    changed = true;
                }
            }
        }
    } while(changed);

    for(int i = 0; i < region->blocks.length; i++) {
        if(!flow->reachable[i]) continue;
        if(flow->root[i])
            flow->dom[i][i / 64] = UINT64_C(1) << (i % 64);
        else
            for(int w = 0; w < JIT_OPT_DOM_WORDS; w++) flow->dom[i][w] = UINT64_MAX;
    }
    do {
        changed = false;
        for(int i = 0; i < region->blocks.length; i++) {
            if(!flow->reachable[i] || flow->root[i]) continue;
            const JitBlock* block = jit_region_block_const(region, (JitBlockId)i);
            uint64_t next[JIT_OPT_DOM_WORDS];
            for(int w = 0; w < JIT_OPT_DOM_WORDS; w++) next[w] = UINT64_MAX;
            c11__foreach(JitBlockId, &block->predecessors, pred) {
                if(!flow->reachable[*pred]) continue;
                for(int w = 0; w < JIT_OPT_DOM_WORDS; w++) next[w] &= flow->dom[*pred][w];
            }
            next[i / 64] |= UINT64_C(1) << (i % 64);
            if(memcmp(next, flow->dom[i], sizeof(next)) != 0) {
                memcpy(flow->dom[i], next, sizeof(next));
                changed = true;
            }
        }
    } while(changed);
    return true;
}

static bool scalar_expression(const JitRegion* region, const JitInst* inst) {
    if(inst->removed || inst->result == JIT_INVALID_VALUE || inst->effects != JIT_EFFECT_NONE ||
       !jit_opcode_is_pure(inst->op) ||
       inst->op == JIT_OP_PHI)
        return false;
    JitType type = inst->type.representation;
    if(type != JIT_TYPE_I64 && type != JIT_TYPE_F64 && type != JIT_TYPE_BOOL) return false;
    const JitValueId* operands = jit_inst_operands(region, inst);
    for(uint32_t i = 0; i < inst->operands.count; i++) {
        type = jit_region_value_const(region, operands[i])->type.representation;
        if(type != JIT_TYPE_I64 && type != JIT_TYPE_F64 && type != JIT_TYPE_BOOL) return false;
    }
    return true;
}

typedef enum SccpKind {
    SCCP_UNKNOWN,
    SCCP_CONSTANT,
    SCCP_OVERDEFINED,
} SccpKind;

typedef struct SccpValue {
    SccpKind kind;
    JitOpcode op;
    JitImmediate imm;
} SccpValue;

static bool sccp_merge(SccpValue* into, SccpValue value) {
    if(value.kind == SCCP_UNKNOWN || into->kind == SCCP_OVERDEFINED) return false;
    if(into->kind == SCCP_UNKNOWN) {
        *into = value;
        return true;
    }
    if(value.kind == SCCP_OVERDEFINED || into->op != value.op ||
       (into->op == JIT_OP_CONST_BOOL ? into->imm.u32 != value.imm.u32
                                      : into->imm.u64 != value.imm.u64)) {
        into->kind = SCCP_OVERDEFINED;
        return true;
    }
    return false;
}

static SccpValue sccp_evaluate(const JitRegion* region, const JitInst* inst,
                               const SccpValue* values) {
    SccpValue out = {SCCP_OVERDEFINED, JIT_OP_NOP, {0}};
    if(inst->effects != JIT_EFFECT_NONE) return out;
    if(inst->op == JIT_OP_CONST_I64 || inst->op == JIT_OP_CONST_F64 || inst->op == JIT_OP_CONST_BOOL) {
        out.kind = SCCP_CONSTANT;
        out.op = inst->op;
        out.imm = inst->imm;
        if(out.op == JIT_OP_CONST_BOOL) {
            const bool value = out.imm.u32 != 0;
            out.imm.u64 = 0;
            out.imm.u32 = value;
        }
        return out;
    }
    switch(inst->op) {
        case JIT_OP_ADD_I64: case JIT_OP_SUB_I64: case JIT_OP_MUL_I64:
        case JIT_OP_AND_I64: case JIT_OP_OR_I64: case JIT_OP_XOR_I64:
        case JIT_OP_EQ_I64: case JIT_OP_NE_I64: case JIT_OP_LT_I64:
        case JIT_OP_LE_I64: case JIT_OP_GT_I64: case JIT_OP_GE_I64:
        case JIT_OP_NEG_I64: case JIT_OP_NOT_I64: case JIT_OP_NOT_BOOL:
            break;
        default: return out;
    }
    const uint32_t count = inst->op == JIT_OP_NEG_I64 || inst->op == JIT_OP_NOT_I64 ||
                           inst->op == JIT_OP_NOT_BOOL ? 1u : 2u;
    if(inst->operands.count != count) return out;
    const JitValueId* operands = jit_inst_operands(region, inst);
    bool unknown = false;
    for(uint32_t i = 0; i < count; i++) {
        if(values[operands[i]].kind == SCCP_OVERDEFINED) return out;
        unknown |= values[operands[i]].kind == SCCP_UNKNOWN;
    }
    if(unknown) {
        out.kind = SCCP_UNKNOWN;
        return out;
    }
    if(inst->op == JIT_OP_NOT_BOOL) {
        if(values[operands[0]].op != JIT_OP_CONST_BOOL) return out;
        out.kind = SCCP_CONSTANT;
        out.op = JIT_OP_CONST_BOOL;
        out.imm.u32 = !values[operands[0]].imm.u32;
        return out;
    }
    if(values[operands[0]].op != JIT_OP_CONST_I64 ||
       (count == 2 && values[operands[1]].op != JIT_OP_CONST_I64))
        return out;
    const int64_t a = values[operands[0]].imm.i64;
    const int64_t b = count == 2 ? values[operands[1]].imm.i64 : 0;
    int64_t result = 0;
    bool boolean = false;
    bool is_boolean = false;
    switch(inst->op) {
        case JIT_OP_ADD_I64: if(!safe_add_i64(a, b, &result)) return out; break;
        case JIT_OP_SUB_I64: if(!safe_sub_i64(a, b, &result)) return out; break;
        case JIT_OP_MUL_I64: if(!safe_mul_i64(a, b, &result)) return out; break;
        case JIT_OP_AND_I64: result = a & b; break;
        case JIT_OP_OR_I64: result = a | b; break;
        case JIT_OP_XOR_I64: result = a ^ b; break;
        case JIT_OP_NEG_I64: if(a == INT64_MIN) return out; result = -a; break;
        case JIT_OP_NOT_I64: result = ~a; break;
        case JIT_OP_EQ_I64: is_boolean = true; boolean = a == b; break;
        case JIT_OP_NE_I64: is_boolean = true; boolean = a != b; break;
        case JIT_OP_LT_I64: is_boolean = true; boolean = a < b; break;
        case JIT_OP_LE_I64: is_boolean = true; boolean = a <= b; break;
        case JIT_OP_GT_I64: is_boolean = true; boolean = a > b; break;
        case JIT_OP_GE_I64: is_boolean = true; boolean = a >= b; break;
        default: return out;
    }
    out.kind = SCCP_CONSTANT;
    out.op = is_boolean ? JIT_OP_CONST_BOOL : JIT_OP_CONST_I64;
    if(is_boolean) out.imm.u32 = boolean;
    else out.imm.i64 = result;
    return out;
}

bool jit_opt_conditional_constants(JitRegion* region) {
    if(region->blocks.length <= 1 || region->blocks.length > JIT_OPT_MAX_BLOCKS ||
       region->values.length > JIT_OPT_MAX_SCCP_VALUES)
        return false;
    bool has_phi = false;
    c11__foreach(JitInst, &region->insts, inst) {
        if(!inst->removed && inst->op == JIT_OP_PHI) {
            has_phi = true;
            break;
        }
    }
    if(!has_phi) return false;
    bool reachable[JIT_OPT_MAX_BLOCKS] = {false};
    uint64_t edges[JIT_OPT_MAX_BLOCKS][JIT_OPT_DOM_WORDS] = {{0}};
    SccpValue values[JIT_OPT_MAX_SCCP_VALUES];
    memset(values, 0, (size_t)region->values.length * sizeof(*values));
    for(int b = 0; b < region->blocks.length; b++) {
        const JitBlock* block = jit_region_block_const(region, (JitBlockId)b);
        reachable[b] = block->id == region->entry_block || (block->flags & JIT_BLOCK_ENTRY) != 0;
    }
    bool progress = false;
    unsigned iteration = 0;
    do {
        progress = false;
        for(int b = 0; b < region->blocks.length; b++) {
            if(!reachable[b]) continue;
            const JitBlock* block = jit_region_block_const(region, (JitBlockId)b);
            c11__foreach(JitInstId, &block->insts, id) {
                const JitInst* inst = jit_region_inst_const(region, *id);
                if(inst->removed || inst->result == JIT_INVALID_VALUE) continue;
                SccpValue next = {SCCP_UNKNOWN, JIT_OP_NOP, {0}};
                if(inst->op == JIT_OP_PHI) {
                    if(inst->effects != JIT_EFFECT_NONE || block->id == region->entry_block ||
                       (block->flags & JIT_BLOCK_ENTRY) != 0 ||
                       inst->operands.count != (uint32_t)block->predecessors.length) {
                        next.kind = SCCP_OVERDEFINED;
                    } else {
                        const JitValueId* operands = jit_inst_operands(region, inst);
                        for(uint32_t i = 0; i < inst->operands.count; i++) {
                            JitBlockId pred = c11__getitem(JitBlockId, &block->predecessors, i);
                            if(edges[pred][b / 64] & (UINT64_C(1) << (b % 64)))
                                sccp_merge(&next, values[operands[i]]);
                        }
                    }
                } else {
                    next = sccp_evaluate(region, inst, values);
                }
                progress |= sccp_merge(&values[inst->result], next);
            }
            if(block->insts.length == 0) continue;
            const JitInst* term = jit_region_inst_const(region, c11_vector__back(JitInstId, &block->insts));
            const SccpValue* condition = NULL;
            if(term->op == JIT_OP_BRANCH && term->operands.count == 1)
                condition = &values[jit_inst_operands(region, term)[0]];
            c11__foreach(JitBlockId, &block->successors, succ) {
                if(condition != NULL && condition->kind == SCCP_UNKNOWN) continue;
                if(condition != NULL && condition->kind == SCCP_CONSTANT &&
                   condition->op == JIT_OP_CONST_BOOL &&
                   *succ != (condition->imm.u32 ? term->imm.u32 : term->aux))
                    continue;
                const uint64_t bit = UINT64_C(1) << (*succ % 64);
                if((edges[b][*succ / 64] & bit) == 0) {
                    edges[b][*succ / 64] |= bit;
                    progress = true;
                }
                if(!reachable[*succ]) {
                    reachable[*succ] = true;
                    progress = true;
                }
            }
        }
    } while(progress && ++iteration < 128);
    if(progress) return false;

    bool changed = false;
    for(int b = 0; b < region->blocks.length; b++) {
        if(!reachable[b]) continue;
        const JitBlock* block = jit_region_block_const(region, (JitBlockId)b);
        c11__foreach(JitInstId, &block->insts, id) {
            JitInst* inst = jit_region_inst(region, *id);
            if(inst->removed || inst->result == JIT_INVALID_VALUE ||
               inst->op == JIT_OP_CONST_I64 || inst->op == JIT_OP_CONST_BOOL || inst->op == JIT_OP_CONST_F64)
                continue;
            const SccpValue* value = &values[inst->result];
            if(value->kind != SCCP_CONSTANT) continue;
            if(value->op == JIT_OP_CONST_I64 && inst->type.representation == JIT_TYPE_I64)
                make_const_i64(region, inst, value->imm.i64);
            else if(value->op == JIT_OP_CONST_BOOL && inst->type.representation == JIT_TYPE_BOOL)
                make_const_bool(region, inst, value->imm.u32 != 0);
            else if(value->op == JIT_OP_CONST_F64 && inst->type.representation == JIT_TYPE_F64) {
                make_const_f64(region, inst, value->imm.f64);
                inst->imm.u64 = value->imm.u64;
            }
            else
                continue;
            changed = true;
        }
    }
    if(changed) jit_region_recompute_uses(region);
    return changed;
}

bool jit_opt_gvn(JitRegion* region) {
    bool changed = false;
    /* Deliberately local and quadratic. Regions are small and this keeps compile latency tiny. */
    c11__foreach(JitBlock, &region->blocks, block) {
        for(int i = 0; i < block->insts.length; i++) {
            JitInst* inst = jit_region_inst(region, c11__getitem(JitInstId, &block->insts, i));
            if(inst->removed || inst->result == JIT_INVALID_VALUE || !jit_opcode_is_pure(inst->op) ||
               inst->op == JIT_OP_PHI)
                continue;
            for(int j = 0; j < i; j++) {
                JitInst* prev = jit_region_inst(region, c11__getitem(JitInstId, &block->insts, j));
                if(prev->removed || prev->result == JIT_INVALID_VALUE ||
                   !jit_opcode_is_pure(prev->op))
                    continue;
                if(same_expression(region, inst, prev)) {
                    changed |= replace_and_remove(region, inst, prev->result);
                    break;
                }
            }
        }
    }
    if(region->blocks.length <= 1) return changed;
    JitOptFlow flow;
    if(!opt_flow_init(region, &flow)) return changed;
    c11__foreach(JitBlock, &region->blocks, block) {
        if(!flow.reachable[block->id]) continue;
        for(int i = 0; i < block->insts.length; i++) {
            JitInst* inst = jit_region_inst(region, c11__getitem(JitInstId, &block->insts, i));
            if(!scalar_expression(region, inst)) continue;
            bool replaced = false;
            for(int b = 0; b < region->blocks.length && !replaced; b++) {
                if((JitBlockId)b == block->id || !flow.reachable[b] ||
                   !opt_dominates(&flow, (JitBlockId)b, block->id))
                    continue;
                const JitBlock* dom = jit_region_block_const(region, (JitBlockId)b);
                c11__foreach(JitInstId, &dom->insts, prev_id) {
                    const JitInst* prev = jit_region_inst_const(region, *prev_id);
                    if(!prev->removed && prev->result != JIT_INVALID_VALUE && prev->effects == JIT_EFFECT_NONE &&
                       same_expression(region, inst, prev)) {
                        changed |= replace_and_remove(region, inst, prev->result);
                        replaced = true;
                        break;
                    }
                }
            }
        }
    }
    return changed;
}

static bool licm_safe(const JitInst* inst) {
    if(inst->removed || inst->result == JIT_INVALID_VALUE || inst->effects != JIT_EFFECT_NONE ||
       inst->resume_state != JIT_INVALID_STATE)
        return false;
    switch(inst->op) {
        case JIT_OP_CONST_I64: case JIT_OP_CONST_BOOL:
        case JIT_OP_AND_I64: case JIT_OP_OR_I64: case JIT_OP_XOR_I64:
        case JIT_OP_NOT_I64: case JIT_OP_NOT_BOOL:
        case JIT_OP_EQ_I64: case JIT_OP_NE_I64: case JIT_OP_LT_I64:
        case JIT_OP_LE_I64: case JIT_OP_GT_I64: case JIT_OP_GE_I64:
            return true;
        default: return false;
    }
}

/*
 * Instructions that may leave the region (an overflow check, a type guard)
 * can be hoisted too, when nothing has happened yet that an exit would have
 * to undo: every block from the region entry to the preheader is free of
 * writes, calls and barriers, so an exit from the preheader is "resume the
 * interpreter at the region's entry PC with the frame as it is". Hoisted
 * guards take that exit (no resume state, the entry PC as source), which is
 * the exit the entry checks already use. A guard that would never have run
 * (its path untaken) may then fail spuriously; the region is re-entered after
 * the interpreter's iteration and the usual exit counters cap the cost.
 *
 * Checked integer arithmetic reads nothing. A LOAD_FIELD reads a frame
 * register (frame slots are written only by exits) and an object's fields,
 * which are invariant in a loop without heap writes other than list items and
 * iterators, calls or barriers (`licm_loop_clean`); the collector runs only at
 * interpreter safepoints, so an object pointer kept across iterations stays
 * valid. CHECK_TYPE and the frame-register guards stay where they are.
 */
/*
 * What a loop (or the path from the region entry to a preheader) does that
 * matters to hoisting. `heap_dirty`: something may have changed an object's
 * fields or a container's header (calls, allocations, barriers, heap writes
 * other than list items and iterators). `restartable`: re-running it from
 * the region's entry pc in the interpreter is harmless (no calls,
 * allocations, barriers, heap writes other than list items; frame register
 * writes recompute the same values). `regs`: frame registers written.
 */
typedef struct LicmEffects {
    bool heap_dirty;
    bool restartable;
    bool runtime_dirty; /* a write to runtime state other than a frame register */
    uint64_t regs[4];
} LicmEffects;

static void licm_effects_init(LicmEffects* e) {
    e->heap_dirty = false;
    e->restartable = true;
    e->runtime_dirty = false;
    memset(e->regs, 0, sizeof(e->regs));
}

static void licm_effects_add_block(LicmEffects* e, const JitRegion* region, const JitBlock* block) {
    c11__foreach(JitInstId, &block->insts, id) {
        const JitInst* inst = jit_region_inst_const(region, *id);
        if(inst->removed || inst->op == JIT_OP_GUARDED_REG || inst->op == JIT_OP_SAFEPOINT || inst->op == JIT_OP_POLL)
            continue;
        if(inst->op == JIT_OP_STORE_REG || (inst->op == JIT_OP_ITEM_LOAD && inst->result == JIT_INVALID_VALUE)) {
            const uint32_t reg = inst->aux & 0xFFu;
            e->regs[reg / 64u] |= UINT64_C(1) << (reg % 64u);
            continue;
        }
        if(inst->op == JIT_OP_ITEM_STORE) continue;
        if(inst->op == JIT_OP_RANGE_STORE) {
            e->restartable = false; /* the iterator moved on */
            continue;
        }
        const uint32_t side = JIT_EFFECT_WRITE_HEAP | JIT_EFFECT_CALL | JIT_EFFECT_ALLOCATE | JIT_EFFECT_BARRIER;
        if(inst->effects & side) {
            e->heap_dirty = true;
            e->restartable = false;
        }
        if(inst->effects & JIT_EFFECT_WRITE_RUNTIME) e->runtime_dirty = true;
    }
}

/* The frame register (or global slot) a region load reads is left alone by the loop. */
static bool licm_receiver_stable(const JitInst* inst, const LicmEffects* loop) {
    const uint32_t reg = inst->aux;
    if(reg & 0x100u) return !loop->runtime_dirty; /* a module global's slot */
    return (loop->regs[(reg & 0xFFu) / 64u] & (UINT64_C(1) << ((reg & 0xFFu) % 64u))) == 0u;
}

/*
 * Instructions that may leave the region (an overflow check, a type guard)
 * can be hoisted too, when an exit from the preheader can be expressed:
 * either nothing happened since the region entry that re-running it would
 * repeat (`restartable`: the guard exits to the entry pc with no resume
 * state, like the entry checks), or through the header's resume state with
 * entry-side values (licm_hoist_state). A guard that would never have run
 * (its path untaken) may then fail spuriously; the region is re-entered after
 * the interpreter's iteration and the usual exit counters cap the cost.
 *
 * Checked integer arithmetic reads nothing. LOAD_FIELD and ITEM_DATA read a
 * frame register (or a pointer operand) and an object's fields / a
 * container's header, invariant when the loop writes no object and leaves
 * that register alone; the collector runs only at interpreter safepoints, so
 * an object pointer kept across iterations stays valid.
 */
static bool licm_guarded_candidate(const JitInst* inst, const LicmEffects* loop) {
    if(inst->removed || inst->result == JIT_INVALID_VALUE || inst->resume_state == JIT_INVALID_STATE)
        return false;
    switch(inst->op) {
        case JIT_OP_ADD_I64: case JIT_OP_SUB_I64: case JIT_OP_MUL_I64:
            return inst->effects == JIT_EFFECT_NONE;
        case JIT_OP_LOAD_FIELD:
            return !loop->heap_dirty && inst->operands.count == 0 && inst->type.representation != JIT_TYPE_VOID &&
                   licm_receiver_stable(inst, loop);
        case JIT_OP_ITEM_DATA:
            return !loop->heap_dirty && (inst->operands.count != 0 || licm_receiver_stable(inst, loop));
        default: return false;
    }
}

/* Reads of memory the loop never writes, without a guard. */
static bool licm_read_candidate(const JitInst* inst, const LicmEffects* loop) {
    return !inst->removed && inst->result != JIT_INVALID_VALUE && inst->resume_state == JIT_INVALID_STATE &&
           inst->op == JIT_OP_ITEM_LENGTH && !loop->heap_dirty &&
           (inst->operands.count > 1 || licm_receiver_stable(inst, loop));
}

/* The blocks of the natural loop with back edge latch -> header, or false when
 * some predecessor of a member is not dominated by the header. */
static bool licm_loop_members(const JitRegion* region, const JitOptFlow* flow, JitBlockId latch, JitBlockId header,
                              bool* member) {
    JitBlockId work[JIT_OPT_MAX_BLOCKS];
    int count = 0;
    memset(member, 0, sizeof(bool) * (size_t)JIT_OPT_MAX_BLOCKS);
    member[header] = true;
    if(latch != header) {
        member[latch] = true;
        work[count++] = latch;
    }
    while(count > 0) {
        const JitBlock* block = jit_region_block_const(region, work[--count]);
        c11__foreach(JitBlockId, &block->predecessors, pred) {
            if(!flow->reachable[*pred] || member[*pred]) continue;
            if(!opt_dominates(flow, header, *pred)) return false;
            member[*pred] = true;
            work[count++] = *pred;
        }
    }
    return true;
}

/* The loop's one predecessor outside it, or INVALID. */
static JitBlockId licm_outside_pred(const JitRegion* region, const bool* member, JitBlockId header) {
    JitBlockId pred = JIT_INVALID_BLOCK;
    const JitBlock* head = jit_region_block_const(region, header);
    c11__foreach(JitBlockId, &head->predecessors, p) {
        if(member[*p]) continue;
        if(pred != JIT_INVALID_BLOCK) return JIT_INVALID_BLOCK;
        pred = *p;
    }
    return pred;
}

/*
 * A preheader of its own for a loop whose outside predecessor branches
 * elsewhere too (an inner loop headed by `while`, a loop after an `if`):
 * hoisted code must run only on the way into the loop. The new block takes
 * the predecessor's place among the header's predecessors, so phis keep
 * their operand order.
 */
static bool licm_split_preheaders(JitRegion* region, JitOptFlow* flow) {
    bool changed = false;
    for(int latch = 0; latch < region->blocks.length; latch++) {
        if(!flow->reachable[latch]) continue;
        const JitBlock* latch_block = jit_region_block_const(region, (JitBlockId)latch);
        for(int si = 0; si < latch_block->successors.length; si++) {
            const JitBlockId header = c11__getitem(JitBlockId, &latch_block->successors, si);
            if(!opt_dominates(flow, header, (JitBlockId)latch) || flow->root[header]) continue;
            bool member[JIT_OPT_MAX_BLOCKS];
            if(!licm_loop_members(region, flow, (JitBlockId)latch, header, member)) continue;
            const JitBlockId pred = licm_outside_pred(region, member, header);
            if(pred == JIT_INVALID_BLOCK) continue;
            if(jit_region_block_const(region, pred)->successors.length == 1) continue;
            if(region->blocks.length >= JIT_OPT_MAX_BLOCKS) return changed;
            const uint32_t frequency = jit_region_block_const(region, pred)->frequency;
            const JitBlockId nb = jit_region_add_block(region, frequency, 0);
            JitBuilder builder;
            jit_builder_init(&builder, region, nb);
            const JitBlock* head = jit_region_block_const(region, header);
            if(head->insts.length > 0) {
                const JitInst* first = jit_region_inst_const(region, c11__getitem(JitInstId, &head->insts, 0));
                jit_builder_set_source(&builder, first->source.bytecode_ip, first->source.line);
            }
            jit_builder_jump(&builder, header);
            JitBlock* p = jit_region_block(region, pred);
            JitInst* term = jit_region_inst(region, c11_vector__back(JitInstId, &p->insts));
            if(term->op == JIT_OP_JUMP) {
                if(term->aux == header) term->aux = nb;
            } else if(term->op == JIT_OP_BRANCH) {
                if(term->imm.u32 == header) term->imm.u32 = nb;
                if(term->aux == header) term->aux = nb;
            } else {
                continue; /* cannot retarget: leave the loop alone */
            }
            /* Predecessor lists follow block order (jit_region_rebuild_cfg, which
             * other passes call): rebuild, then put the header's phi operands
             * in the new order, the new block taking the predecessor's. */
            JitBlockId old_preds[JIT_OPT_MAX_BLOCKS];
            int old_count = 0;
            c11__foreach(JitBlockId, &jit_region_block(region, header)->predecessors, op) {
                if(old_count < JIT_OPT_MAX_BLOCKS) old_preds[old_count++] = *op;
            }
            jit_region_rebuild_cfg(region);
            JitBlock* h = jit_region_block(region, header);
            c11__foreach(JitInstId, &h->insts, hid) {
                JitInst* phi = jit_region_inst(region, *hid);
                if(phi->removed || phi->op != JIT_OP_PHI) continue;
                if((int)phi->operands.count != old_count || h->predecessors.length != old_count) continue;
                JitValueId* ops = c11__at(JitValueId, &region->operands, phi->operands.offset);
                JitValueId old_ops[JIT_OPT_MAX_BLOCKS];
                for(int k = 0; k < old_count; k++) old_ops[k] = ops[k];
                for(int k = 0; k < h->predecessors.length; k++) {
                    JitBlockId np = c11__getitem(JitBlockId, &h->predecessors, k);
                    if(np == nb) np = pred;
                    for(int o = 0; o < old_count; o++)
                        if(old_preds[o] == np) ops[k] = old_ops[o];
                }
            }
            changed = true;
            /* Dominators changed: rebuild them before looking further. */
            if(!opt_flow_init(region, flow)) return changed;
            latch_block = jit_region_block_const(region, (JitBlockId)latch);
        }
    }
    return changed;
}

/*
 * A resume state for guards hoisted into the preheader: the header's state
 * (the one on the latch's POLL, at the header's pc) with every loop-carried
 * value replaced by what it is on the way in (the matching header phi's
 * preheader operand). INVALID when some value has no entry-side equivalent.
 */
static JitStateId licm_hoist_state(JitRegion* region, const JitOptFlow* flow, const JitBlockId* owner,
                                   const bool* member, JitBlockId header, JitBlockId preheader, int32_t* pc_out) {
    JitStateId source = JIT_INVALID_STATE;
    for(int b = 0; b < region->blocks.length && source == JIT_INVALID_STATE; b++) {
        if(!member[b]) continue;
        const JitBlock* block = jit_region_block_const(region, (JitBlockId)b);
        c11__foreach(JitInstId, &block->insts, id) {
            const JitInst* inst = jit_region_inst_const(region, *id);
            if(!inst->removed && inst->op == JIT_OP_POLL && inst->resume_state != JIT_INVALID_STATE) {
                source = inst->resume_state;
                break;
            }
        }
    }
    if(source == JIT_INVALID_STATE) return JIT_INVALID_STATE;
    const JitBlock* head = jit_region_block_const(region, header);
    int pre_index = -1;
    for(int i = 0; i < head->predecessors.length; i++)
        if(c11__getitem(JitBlockId, &head->predecessors, i) == preheader) pre_index = i;
    if(pre_index < 0) return JIT_INVALID_STATE;
    const JitState* state = c11__at(JitState, &region->states, source);
    if(state->locals.count + state->stack.count > 256) return JIT_INVALID_STATE;
    JitValueId mapped[256];
    const JitValueId* lists[2] = {jit_state_locals(region, state), jit_state_stack(region, state)};
    const uint32_t counts[2] = {state->locals.count, state->stack.count};
    uint32_t n = 0;
    for(int part = 0; part < 2; part++) {
        for(uint32_t i = 0; i < counts[part]; i++) {
            const JitValueId v = lists[part][i];
            JitValueId out = v;
            const JitInstId def = v < (JitValueId)region->values.length ? jit_region_value_const(region, v)->def : JIT_INVALID_INST;
            if(def < (JitInstId)region->insts.length && owner[def] != JIT_INVALID_BLOCK) {
                const JitInst* di = jit_region_inst_const(region, def);
                if(di->op == JIT_OP_PHI && owner[def] == header) {
                    out = jit_inst_operands(region, di)[pre_index];
                } else if(member[owner[def]]) {
                    /* Carried without being a phi itself: the phi it feeds on the backedge. */
                    out = JIT_INVALID_VALUE;
                    c11__foreach(JitInstId, &head->insts, hid) {
                        const JitInst* phi = jit_region_inst_const(region, *hid);
                        if(phi->removed || phi->op != JIT_OP_PHI) continue;
                        const JitValueId* ops = jit_inst_operands(region, phi);
                        for(uint32_t k = 0; k < phi->operands.count && out == JIT_INVALID_VALUE; k++) {
                            const JitBlockId pk = c11__getitem(JitBlockId, &head->predecessors, (int)k);
                            if(member[pk] && ops[k] == v) out = ops[pre_index];
                        }
                        if(out != JIT_INVALID_VALUE) break;
                    }
                    if(out == JIT_INVALID_VALUE) return JIT_INVALID_STATE;
                } else if(!opt_dominates(flow, owner[def], preheader)) {
                    return JIT_INVALID_STATE;
                }
            }
            mapped[n++] = out;
        }
    }
    *pc_out = state->bytecode_ip;
    return jit_region_clone_state(region, source, mapped, counts[0], mapped + counts[0], counts[1]);
}

bool jit_opt_licm(JitRegion* region) {
    if(region->blocks.length <= 1 || region->insts.length > JIT_OPT_MAX_LICM_INSTS) return false;
    JitOptFlow flow;
    if(!opt_flow_init(region, &flow)) return false;
    bool changed = licm_split_preheaders(region, &flow);
    if(region->insts.length > JIT_OPT_MAX_LICM_INSTS) return changed;
    JitBlockId owner[JIT_OPT_MAX_LICM_INSTS];
    for(int i = 0; i < region->insts.length; i++) owner[i] = JIT_INVALID_BLOCK;
    c11__foreach(JitBlock, &region->blocks, block) {
        c11__foreach(JitInstId, &block->insts, id) owner[*id] = block->id;
    }
    for(int latch = 0; latch < region->blocks.length; latch++) {
        if(!flow.reachable[latch]) continue;
        const JitBlock* latch_block = jit_region_block_const(region, (JitBlockId)latch);
        c11__foreach(JitBlockId, &latch_block->successors, header_ptr) {
            const JitBlockId header = *header_ptr;
            if(!opt_dominates(&flow, header, (JitBlockId)latch) || flow.root[header]) continue;
            bool member[JIT_OPT_MAX_BLOCKS];
            if(!licm_loop_members(region, &flow, (JitBlockId)latch, header, member)) continue;
            const JitBlockId preheader = licm_outside_pred(region, member, header);
            if(preheader == JIT_INVALID_BLOCK) continue;
            JitBlock* pre = jit_region_block(region, preheader);
            if(pre->successors.length != 1 || pre->insts.length == 0) continue;
            /* Guards may move when an exit from the preheader can be expressed:
             * the path from the entry can be re-run (entry_clean: restart at the
             * entry pc), else through the header's state (licm_hoist_state). */
            LicmEffects entry_effects, loop_effects;
            licm_effects_init(&entry_effects);
            licm_effects_init(&loop_effects);
            for(int b = 0; b < region->blocks.length; b++) {
                if(flow.reachable[b] && opt_dominates(&flow, (JitBlockId)b, preheader))
                    licm_effects_add_block(&entry_effects, region, jit_region_block_const(region, (JitBlockId)b));
                if(member[b]) licm_effects_add_block(&loop_effects, region, jit_region_block_const(region, (JitBlockId)b));
            }
            const bool entry_clean = region->entry_ip >= 0 && entry_effects.restartable;
            JitStateId hoist_state = JIT_INVALID_STATE;
            int32_t hoist_pc = -1;
            bool hoist_state_tried = false;
            bool progress;
            do {
                progress = false;
                for(int b = 0; b < region->blocks.length; b++) {
                    if(!member[b]) continue;
                    JitBlock* block = jit_region_block(region, (JitBlockId)b);
                    for(int i = 0; i < block->insts.length; i++) {
                        const JitInstId id = c11__getitem(JitInstId, &block->insts, i);
                        const JitInst* inst = jit_region_inst_const(region, id);
                        const bool guarded = licm_guarded_candidate(inst, &loop_effects);
                        const bool read = licm_read_candidate(inst, &loop_effects);
                        if(!guarded && !read && !licm_safe(inst)) continue;
                        const JitValueId* operands = jit_inst_operands(region, inst);
                        bool invariant = true;
                        for(uint32_t n = 0; n < inst->operands.count && invariant; n++) {
                            const JitInstId def = jit_region_value_const(region, operands[n])->def;
                            if(def >= (JitInstId)region->insts.length || owner[def] == JIT_INVALID_BLOCK ||
                               jit_region_inst_const(region, def)->removed ||
                               member[owner[def]] || !opt_dominates(&flow, owner[def], preheader))
                                invariant = false;
                        }
                        if(!invariant) continue;
                        if(guarded && !entry_clean) {
                            if(!hoist_state_tried) {
                                hoist_state_tried = true;
                                hoist_state = licm_hoist_state(region, &flow, owner, member, header, preheader, &hoist_pc);
                            }
                            if(hoist_state == JIT_INVALID_STATE) continue;
                        }
                        if(guarded) {
                            JitInst* moved = jit_region_inst(region, id);
                            moved->resume_state = entry_clean ? JIT_INVALID_STATE : hoist_state;
                            moved->source.bytecode_ip = entry_clean ? region->entry_ip : hoist_pc;
                        }
                        c11_vector__erase(JitInstId, &block->insts, i);
                        jit_scratch_insert(JitInstId, region->use_scratch ? &region->scratch : NULL,
                                           &pre->insts, pre->insts.length - 1, id);
                        owner[id] = preheader;
                        i--;
                        changed = true;
                        progress = true;
                    }
                }
            } while(progress);
        }
    }
    if(changed) jit_region_recompute_uses(region);
    return changed;
}

static bool guard_invalidates(const JitInst* inst) {
    /* A list item store never writes a frame register. */
    if(inst->removed || inst->op == JIT_OP_ITEM_STORE) return false;
    const uint32_t writes = JIT_EFFECT_WRITE_RUNTIME | JIT_EFFECT_WRITE_HEAP |
                            JIT_EFFECT_CALL | JIT_EFFECT_ALLOCATE;
    return (inst->effects & writes) != 0 ||
           (inst->op != JIT_OP_GUARDED_REG && (inst->effects & JIT_EFFECT_BARRIER) != 0);
}

static bool guard_paths_clean(const JitRegion* region, JitBlockId source, int source_index,
                              JitBlockId target, int target_index) {
    bool visited[JIT_OPT_MAX_BLOCKS][2] = {{false}};
    JitBlockId queue_block[JIT_OPT_MAX_BLOCKS * 2];
    bool queue_dirty[JIT_OPT_MAX_BLOCKS * 2];
    int front = 0, back = 0;
    bool dirty = false;
    const JitBlock* first = jit_region_block_const(region, source);
    for(int i = source_index + 1; i < first->insts.length; i++)
        dirty |= guard_invalidates(jit_region_inst_const(region, c11__getitem(JitInstId, &first->insts, i)));
    c11__foreach(JitBlockId, &first->successors, succ) {
        if(!visited[*succ][dirty]) {
            visited[*succ][dirty] = true;
            queue_block[back] = *succ;
            queue_dirty[back++] = dirty;
        }
    }
    while(front < back) {
        const JitBlockId id = queue_block[front];
        dirty = queue_dirty[front++];
        const JitBlock* block = jit_region_block_const(region, id);
        for(int i = 0; i < block->insts.length; i++) {
            if(id == source && i == source_index) dirty = false;
            if(id == target && i == target_index && dirty) return false;
            dirty |= guard_invalidates(jit_region_inst_const(region, c11__getitem(JitInstId, &block->insts, i)));
        }
        c11__foreach(JitBlockId, &block->successors, succ) {
            if(!visited[*succ][dirty]) {
                visited[*succ][dirty] = true;
                queue_block[back] = *succ;
                queue_dirty[back++] = dirty;
            }
        }
    }
    return true;
}

bool jit_opt_redundant_guards(JitRegion* region) {
    bool changed = false;
    c11__foreach(JitBlock, &region->blocks, block) {
        for(int i = 0; i < block->insts.length; i++) {
            JitInst* inst = jit_region_inst(region, c11__getitem(JitInstId, &block->insts, i));
            if(inst->removed || inst->op != JIT_OP_GUARDED_REG || inst->result == JIT_INVALID_VALUE ||
               inst->imm.u32 > INT16_MAX ||
               (inst->effects & (JIT_EFFECT_WRITE_RUNTIME | JIT_EFFECT_WRITE_HEAP |
                                 JIT_EFFECT_CALL | JIT_EFFECT_ALLOCATE)) != 0)
                continue;
            for(int j = i - 1; j >= 0; j--) {
                const JitInst* prev = jit_region_inst_const(region, c11__getitem(JitInstId, &block->insts, j));
                if(prev->removed) continue;
                if(prev->op == JIT_OP_GUARDED_REG) {
                    if(prev->effects & (JIT_EFFECT_WRITE_RUNTIME | JIT_EFFECT_WRITE_HEAP |
                                        JIT_EFFECT_CALL | JIT_EFFECT_ALLOCATE))
                        break;
                    if(prev->result != JIT_INVALID_VALUE && prev->aux == inst->aux &&
                       prev->imm.u32 == inst->imm.u32 && jit_type_equal(prev->type, inst->type)) {
                        changed |= replace_and_remove(region, inst, prev->result);
                        break;
                    }
                    continue;
                }
                if(guard_invalidates(prev)) break;
            }
        }
    }
    if(region->blocks.length <= 1) return changed;
    JitOptFlow flow;
    if(!opt_flow_init(region, &flow)) return changed;
    c11__foreach(JitBlock, &region->blocks, block) {
        if(!flow.reachable[block->id]) continue;
        for(int i = 0; i < block->insts.length; i++) {
            JitInst* inst = jit_region_inst(region, c11__getitem(JitInstId, &block->insts, i));
            if(inst->removed || inst->op != JIT_OP_GUARDED_REG || inst->result == JIT_INVALID_VALUE ||
               inst->imm.u32 > INT16_MAX || guard_invalidates(inst))
                continue;
            bool replaced = false;
            for(int b = 0; b < region->blocks.length && !replaced; b++) {
                if((JitBlockId)b == block->id || !flow.reachable[b] ||
                   !opt_dominates(&flow, (JitBlockId)b, block->id))
                    continue;
                const JitBlock* dom = jit_region_block_const(region, (JitBlockId)b);
                for(int j = 0; j < dom->insts.length; j++) {
                    const JitInst* prev = jit_region_inst_const(region, c11__getitem(JitInstId, &dom->insts, j));
                    if(prev->removed || prev->op != JIT_OP_GUARDED_REG || prev->result == JIT_INVALID_VALUE ||
                       prev->aux != inst->aux || prev->imm.u32 != inst->imm.u32 ||
                       !jit_type_equal(prev->type, inst->type) || guard_invalidates(prev))
                        continue;
                    if(guard_paths_clean(region, (JitBlockId)b, j, block->id, i)) {
                        changed |= replace_and_remove(region, inst, prev->result);
                        replaced = true;
                        break;
                    }
                }
            }
        }
    }
    return changed;
}

/*
 * Load forwarding in active native regions: a LOAD_FIELD (an instance slot of
 * the object in register aux) or ITEM_ADDR (a list or tuple item's address,
 * bounds-checked) that repeats a dominating identical one reads the same
 * memory, unless something on a path between them may change it. ITEM_STORE
 * writes one list item: never an instance slot, a frame register, a list's
 * length or its items pointer. Allocations and calls may move objects (the
 * collector evacuates), so they end it like any other write.
 */
static bool load_forwardable(const JitInst* inst) {
    return !inst->removed && inst->result != JIT_INVALID_VALUE &&
           (inst->op == JIT_OP_LOAD_FIELD || inst->op == JIT_OP_ITEM_ADDR || inst->op == JIT_OP_ITEM_DATA ||
            inst->op == JIT_OP_ITEM_LENGTH);
}

static bool load_clobbered(const JitInst* inst, uint32_t reg) {
    if(inst->removed || inst->op == JIT_OP_ITEM_STORE) return false;
    if(inst->op == JIT_OP_STORE_REG) return inst->aux == reg;
    /* ITEM_LOAD without a result copies the item into register aux. */
    if(inst->op == JIT_OP_ITEM_LOAD && inst->result == JIT_INVALID_VALUE) return inst->aux == reg;
    return (inst->effects & (JIT_EFFECT_WRITE_RUNTIME | JIT_EFFECT_WRITE_HEAP | JIT_EFFECT_CALL |
                             JIT_EFFECT_ALLOCATE)) != 0;
}

/* No path from instruction source_index of `source` to target_index of
 * `target` runs a clobber of register `reg`'s loads after the source. */
static bool load_paths_clean(const JitRegion* region, JitBlockId source, int source_index, JitBlockId target,
                             int target_index, uint32_t reg) {
    bool visited[JIT_OPT_MAX_BLOCKS][2] = {{false}};
    JitBlockId queue_block[JIT_OPT_MAX_BLOCKS * 2];
    bool queue_dirty[JIT_OPT_MAX_BLOCKS * 2];
    int front = 0, back = 0;
    bool dirty = false;
    const JitBlock* first = jit_region_block_const(region, source);
    for(int i = source_index + 1; i < first->insts.length; i++)
        dirty |= load_clobbered(jit_region_inst_const(region, c11__getitem(JitInstId, &first->insts, i)), reg);
    c11__foreach(JitBlockId, &first->successors, succ) {
        if(!visited[*succ][dirty]) {
            visited[*succ][dirty] = true;
            queue_block[back] = *succ;
            queue_dirty[back++] = dirty;
        }
    }
    while(front < back) {
        const JitBlockId id = queue_block[front];
        dirty = queue_dirty[front++];
        const JitBlock* block = jit_region_block_const(region, id);
        for(int i = 0; i < block->insts.length; i++) {
            if(id == source && i == source_index) dirty = false;
            if(id == target && i == target_index && dirty) return false;
            dirty |= load_clobbered(jit_region_inst_const(region, c11__getitem(JitInstId, &block->insts, i)), reg);
        }
        c11__foreach(JitBlockId, &block->successors, succ) {
            if(!visited[*succ][dirty]) {
                visited[*succ][dirty] = true;
                queue_block[back] = *succ;
                queue_dirty[back++] = dirty;
            }
        }
    }
    return true;
}

bool jit_opt_load_forwarding(JitRegion* region) {
    bool changed = false;
    c11__foreach(JitBlock, &region->blocks, block) {
        for(int i = 0; i < block->insts.length; i++) {
            JitInst* inst = jit_region_inst(region, c11__getitem(JitInstId, &block->insts, i));
            if(!load_forwardable(inst)) continue;
            for(int j = i - 1; j >= 0; j--) {
                const JitInst* prev = jit_region_inst_const(region, c11__getitem(JitInstId, &block->insts, j));
                if(load_forwardable(prev) && same_expression(region, inst, prev)) {
                    changed |= replace_and_remove(region, inst, prev->result);
                    break;
                }
                if(load_clobbered(prev, inst->aux)) break;
            }
        }
    }
    if(region->blocks.length <= 1) return changed;
    JitOptFlow flow;
    if(!opt_flow_init(region, &flow)) return changed;
    c11__foreach(JitBlock, &region->blocks, block) {
        if(!flow.reachable[block->id]) continue;
        for(int i = 0; i < block->insts.length; i++) {
            JitInst* inst = jit_region_inst(region, c11__getitem(JitInstId, &block->insts, i));
            if(!load_forwardable(inst)) continue;
            bool replaced = false;
            for(int b = 0; b < region->blocks.length && !replaced; b++) {
                if((JitBlockId)b == block->id || !flow.reachable[b] || !opt_dominates(&flow, (JitBlockId)b, block->id))
                    continue;
                const JitBlock* dom = jit_region_block_const(region, (JitBlockId)b);
                for(int j = 0; j < dom->insts.length; j++) {
                    const JitInst* prev = jit_region_inst_const(region, c11__getitem(JitInstId, &dom->insts, j));
                    if(!load_forwardable(prev) || !same_expression(region, inst, prev)) continue;
                    if(load_paths_clean(region, (JitBlockId)b, j, block->id, i, inst->aux)) {
                        changed |= replace_and_remove(region, inst, prev->result);
                        replaced = true;
                        break;
                    }
                }
            }
        }
    }
    return changed;
}

static int phi_edge_index(const JitRegion* region, JitBlockId from, JitBlockId to) {
    const JitBlock* block = jit_region_block_const(region, to);
    int index = -1;
    for(int i = 0; i < block->predecessors.length; i++)
        if(c11__getitem(JitBlockId, &block->predecessors, i) == from) index = i;
    if(index < 0) return -1;
    c11__foreach(JitInstId, &block->insts, id) {
        const JitInst* inst = jit_region_inst_const(region, *id);
        if(!inst->removed && inst->op == JIT_OP_PHI &&
           inst->operands.count != (uint32_t)block->predecessors.length)
            return -1;
    }
    return index;
}

static void phi_remove_edge(JitRegion* region, JitBlockId to, int index) {
    const JitBlock* block = jit_region_block_const(region, to);
    c11__foreach(JitInstId, &block->insts, id) {
        JitInst* inst = jit_region_inst(region, *id);
        if(inst->removed || inst->op != JIT_OP_PHI) continue;
        JitValueId* values = c11__at(JitValueId, &region->operands, inst->operands.offset);
        memmove(values + index, values + index + 1,
                (inst->operands.count - (uint32_t)index - 1) * sizeof(*values));
        inst->operands.count--;
    }
}

bool jit_opt_branch_fold(JitRegion* region) {
    bool changed = false;
    c11__foreach(JitBlock, &region->blocks, block) {
        if(block->insts.length == 0) continue;
        JitInst* inst = jit_region_inst(region, c11_vector__back(JitInstId, &block->insts));
        if(inst->removed || inst->op != JIT_OP_BRANCH || inst->operands.count != 1) continue;
        bool condition;
        if(!const_bool(region, jit_inst_operands(region, inst)[0], &condition)) continue;
        const JitBlockId target = condition ? inst->imm.u32 : inst->aux;
        const JitBlockId dead_edge = condition ? inst->aux : inst->imm.u32;
        if(dead_edge != target) {
            const int index = phi_edge_index(region, block->id, dead_edge);
            if(index < 0) continue;
            phi_remove_edge(region, dead_edge, index);
        }
        inst->op = JIT_OP_JUMP;
        inst->operands.count = 0;
        inst->imm.u64 = 0;
        inst->aux = target;
        inst->effects = JIT_EFFECT_NONE;
        jit_region_rebuild_cfg(region);
        changed = true;
    }
    if(changed) jit_region_recompute_uses(region);
    return changed;
}

static bool dead_block_removable(const JitRegion* region, const JitBlock* block) {
    c11__foreach(JitLoop, &region->loops, loop) {
        if(loop->header == block->id || loop->latch == block->id) return false;
        c11__foreach(JitBlockId, &loop->blocks, id) if(*id == block->id) return false;
    }
    c11__foreach(JitInstId, &block->insts, id) {
        const JitInst* def = jit_region_inst_const(region, *id);
        if(def->removed || def->result == JIT_INVALID_VALUE) continue;
        c11__foreach(JitState, &region->states, state) {
            const JitValueId* locals = jit_state_locals(region, state);
            const JitValueId* stack = jit_state_stack(region, state);
            for(uint32_t i = 0; i < state->locals.count; i++) if(locals[i] == def->result) return false;
            for(uint32_t i = 0; i < state->stack.count; i++) if(stack[i] == def->result) return false;
        }
        c11__foreach(JitBlock, &region->blocks, other) {
            if(other->id == block->id) continue;
            c11__foreach(JitInstId, &other->insts, use_id) {
                const JitInst* use = jit_region_inst_const(region, *use_id);
                if(use->removed) continue;
                const JitValueId* operands = jit_inst_operands(region, use);
                for(uint32_t i = 0; i < use->operands.count; i++) {
                    if(operands[i] != def->result) continue;
                    if(use->op == JIT_OP_PHI && i < (uint32_t)other->predecessors.length &&
                       c11__getitem(JitBlockId, &other->predecessors, i) == block->id)
                        continue;
                    return false;
                }
            }
        }
    }
    return true;
}

bool jit_opt_cfg_cleanup(JitRegion* region) {
    if(region->blocks.length <= 1 || region->blocks.length > JIT_OPT_MAX_BLOCKS) return false;
    bool reachable[JIT_OPT_MAX_BLOCKS] = {false};
    for(int b = 0; b < region->blocks.length; b++) {
        const JitBlock* block = jit_region_block_const(region, (JitBlockId)b);
        reachable[b] = block->id == region->entry_block || (block->flags & JIT_BLOCK_ENTRY) != 0;
    }
    bool progress;
    do {
        progress = false;
        for(int b = 0; b < region->blocks.length; b++) {
            if(!reachable[b]) continue;
            const JitBlock* block = jit_region_block_const(region, (JitBlockId)b);
            c11__foreach(JitBlockId, &block->successors, succ) {
                if(!reachable[*succ]) {
                    reachable[*succ] = true;
                    progress = true;
                }
            }
        }
    } while(progress);
    bool changed = false;
    do {
        progress = false;
        for(int b = 0; b < region->blocks.length; b++) {
            JitBlock* block = jit_region_block(region, (JitBlockId)b);
            if(reachable[b] || block->insts.length == 0 || !dead_block_removable(region, block))
                continue;
            JitInst* term = jit_region_inst(region, c11_vector__back(JitInstId, &block->insts));
            bool already_empty = term->op == JIT_OP_JUMP && term->aux == block->id;
            for(int i = 0; i + 1 < block->insts.length; i++)
                if(!jit_region_inst_const(region, c11__getitem(JitInstId, &block->insts, i))->removed)
                    already_empty = false;
            if(already_empty) continue;
            bool valid = true;
            c11__foreach(JitBlockId, &block->successors, succ) {
                if(*succ != block->id && phi_edge_index(region, block->id, *succ) < 0) valid = false;
            }
            if(!valid) continue;
            c11__foreach(JitBlockId, &block->successors, succ) {
                if(*succ != block->id)
                    phi_remove_edge(region, *succ, phi_edge_index(region, block->id, *succ));
            }
            for(int i = 0; i + 1 < block->insts.length; i++)
                jit_region_inst(region, c11__getitem(JitInstId, &block->insts, i))->removed = true;
            term->op = JIT_OP_JUMP;
            term->operands.count = 0;
            term->imm.u64 = 0;
            term->aux = block->id;
            term->effects = JIT_EFFECT_NONE;
            term->resume_state = JIT_INVALID_STATE;
            block->flags &= ~(JIT_BLOCK_LOOP_HEADER | JIT_BLOCK_LOOP_LATCH);
            block->flags |= JIT_BLOCK_COLD;
            jit_region_rebuild_cfg(region);
            progress = true;
            changed = true;
        }
    } while(progress);
    if(changed) jit_region_recompute_uses(region);
    return changed;
}

bool jit_opt_dce(JitRegion* region) {
    bool any_changed = false;
    bool changed;
    do {
        changed = false;
        jit_region_recompute_uses(region);
        c11__foreach(JitInst, &region->insts, inst) {
            if(inst->removed || inst->result == JIT_INVALID_VALUE || !jit_opcode_is_pure(inst->op))
                continue;
            const JitValue* value = jit_region_value_const(region, inst->result);
            if(value->use_count == 0) {
                inst->removed = true;
                inst->op = JIT_OP_NOP;
                inst->operands.count = 0;
                inst->effects = JIT_EFFECT_NONE;
                changed = true;
                any_changed = true;
            }
        }
    } while(changed);

    if(any_changed) jit_region_recompute_uses(region);
    return any_changed;
}
