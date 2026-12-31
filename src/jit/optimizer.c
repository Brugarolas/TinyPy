#include "tinypy/jit/optimizer.h"
#include "tinypy/jit/scratch.h"
#include <assert.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

/* Fixed working-set limits of the analyses below (larger regions are left alone). */
#define JIT_OPT_MAX_BLOCKS 256
#define JIT_OPT_DOM_WORDS (JIT_OPT_MAX_BLOCKS / 64)
#define JIT_OPT_MAX_LICM_INSTS 2048
#define JIT_OPT_MAX_SCCP_VALUES 2048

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
    /* Debug builds and TINYPY_JIT_VERIFY=1: the deep checks after every pass. */
    optimizer->verify_after_each_pass = jit_region_verify_deep_enabled();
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
    {"loop-bounds", jit_opt_loop_bounds},
    {"redundant-guards", jit_opt_redundant_guards},
    {"load-forwarding", jit_opt_load_forwarding},
    {"sink", jit_opt_sink},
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
    if(!jit_region_verify_after(region, "building (before the passes)", error, error_size)) return false;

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
                if(!jit_region_verify_after(region, pass->name, error, error_size)) {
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
    return jit_region_verify_after(region, "the passes", error, error_size);
}

bool jit_optimizer_run(JitOptimizer* optimizer, JitRegion* region, char* error, uint32_t error_size) {
    return optimizer_run(optimizer->passes.data, optimizer->passes.length, optimizer->verify_after_each_pass,
                         optimizer->max_rounds, region, error, error_size);
}

bool jit_optimizer_run_default(JitRegion* region, char* error, uint32_t error_size) {
    JitOptimizer optimizer;
    jit_optimizer_init(&optimizer);
    if(!optimizer_run(default_pipeline, (int)(sizeof(default_pipeline) / sizeof(default_pipeline[0])),
                      optimizer.verify_after_each_pass, optimizer.max_rounds, region, error, error_size))
        return false;
    /* Last: the loops' shape is what the passes above take apart. */
    if(!jit_opt_thread_headers(region)) return true;
    jit_region_rebuild_cfg(region);
    jit_region_recompute_uses(region);
    return jit_region_verify_after(region, "thread-headers", error, error_size);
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
                case JIT_OP_POW_F64:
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

/*
 * Which integer values are known to be >= 0: constants, lengths, checked
 * sums and products of such values (an overflow leaves the region), a
 * square, a mask with one, a shift right, a floor division of such values,
 * a modulo by a positive constant (Python's result has the divisor's sign),
 * and phis all of whose operands are. Phis are assumed so and refuted (the
 * greatest fixpoint: `i = 0; i += 1` carries the fact round the loop).
 */
/* v with positive constant factors stripped: 4*x*x is (4*x)*x, a square. */
static JitValueId ranges_sign_base(const JitRegion* region, JitValueId v) {
    for(int depth = 0; depth < 4; depth++) {
        const JitInst* def = defining_inst(region, v);
        int64_t c;
        if(def == NULL || def->op != JIT_OP_MUL_I64 || def->operands.count != 2 || def->imm.u32 == JIT_IMM_INT_WRAPS)
            return v;
        const JitValueId* ops = jit_inst_operands(region, def);
        if(const_i64(region, ops[0], &c) && c > 0) v = ops[1];
        else if(const_i64(region, ops[1], &c) && c > 0) v = ops[0];
        else return v;
    }
    return v;
}

static void ranges_nonneg(const JitRegion* region, bool* nonneg) {
    for(int i = 0; i < region->values.length; i++) {
        const JitType t = jit_region_value_const(region, (JitValueId)i)->type.representation;
        nonneg[i] = t == JIT_TYPE_I64 || t == JIT_TYPE_BOOL;
    }
    bool changed;
    do {
        changed = false;
        c11__foreach(JitInst, &region->insts, inst) {
            if(inst->removed || inst->result == JIT_INVALID_VALUE || !nonneg[inst->result]) continue;
            const JitValueId* ops = jit_inst_operands(region, inst);
            const uint32_t n = inst->operands.count;
            bool keep;
            switch(inst->op) {
                case JIT_OP_CONST_I64: keep = inst->imm.i64 >= 0; break;
                case JIT_OP_CONST_BOOL: keep = true; break;
                case JIT_OP_ITEM_LENGTH: keep = true; break;
                case JIT_OP_PHI:
                    keep = n > 0;
                    for(uint32_t k = 0; k < n && keep; k++) keep = nonneg[ops[k]];
                    break;
                case JIT_OP_ADD_I64:
                    keep = n == 2 && inst->imm.u32 != JIT_IMM_INT_WRAPS && nonneg[ops[0]] && nonneg[ops[1]];
                    break;
                case JIT_OP_MUL_I64:
                    keep = n == 2 && inst->imm.u32 != JIT_IMM_INT_WRAPS &&
                           ((nonneg[ops[0]] && nonneg[ops[1]]) ||
                            ranges_sign_base(region, ops[0]) == ranges_sign_base(region, ops[1]));
                    break;
                case JIT_OP_AND_I64: keep = n == 2 && (nonneg[ops[0]] || nonneg[ops[1]]); break;
                case JIT_OP_OR_I64: case JIT_OP_XOR_I64:
                    keep = n == 2 && nonneg[ops[0]] && nonneg[ops[1]];
                    break;
                case JIT_OP_SHR_I64: keep = n == 2 && nonneg[ops[0]]; break;
                case JIT_OP_DIV_I64: keep = n >= 2 && nonneg[ops[0]] && nonneg[ops[1]]; break;
                case JIT_OP_MOD_I64: {
                    int64_t d;
                    keep = n >= 2 && const_i64(region, ops[1], &d) && d > 0;
                    break;
                }
                case JIT_OP_EQ_I64: case JIT_OP_NE_I64: case JIT_OP_LT_I64: case JIT_OP_LE_I64:
                case JIT_OP_GT_I64: case JIT_OP_GE_I64: case JIT_OP_NOT_BOOL:
                    keep = inst->type.representation == JIT_TYPE_BOOL;
                    break;
                default: keep = false; break;
            }
            if(!keep) {
                nonneg[inst->result] = false;
                changed = true;
            }
        }
    } while(changed);
}

/*
 * Intervals: what every integer value may be, from constants, lengths, the
 * range loop's bound (below) and arithmetic on such values; phis join their
 * operands and are widened to everything once they keep growing (an
 * accumulator). An exact result (no overflow in the interval arithmetic) of a
 * checked ADD/SUB/MUL means the check can never fire: the instruction becomes
 * a wrapping one without an exit, which also frees the old value of the
 * variable it redefines (the exit state held it) so the allocator can give
 * both the same register.
 *
 * A region headed by a `for` over a range may speculate that the range is
 * small: RANGE_BOUND at every entry (operands: the entry's current, step,
 * count) exits to the interpreter unless every value the loop yields is
 * within 2^k (or in [0, 2^k) when the iterator seen at compile time counted
 * up from zero or above). k is the largest of a few that removes as many
 * checks as the smallest does; no guard is placed when none is removed.
 */
typedef struct Interval {
    int64_t lo, hi; /* lo > hi: not known yet */
} Interval;

#define IV_TOP ((Interval){INT64_MIN, INT64_MAX})
#define IV_UNSET ((Interval){1, 0})

static bool iv_set(Interval a) { return a.lo <= a.hi; }
static bool iv_top(Interval a) { return a.lo == INT64_MIN && a.hi == INT64_MAX; }
static Interval iv_make(int64_t lo, int64_t hi) { return (Interval){lo, hi}; }
static Interval iv_join(Interval a, Interval b) {
    if(!iv_set(a)) return b;
    if(!iv_set(b)) return a;
    return iv_make(a.lo < b.lo ? a.lo : b.lo, a.hi > b.hi ? a.hi : b.hi);
}
static bool iv_equal(Interval a, Interval b) { return a.lo == b.lo && a.hi == b.hi; }

/* Exact interval arithmetic; `*exact` is cleared when a bound overflows. */
static Interval iv_add(Interval a, Interval b, bool* exact) {
    int64_t lo, hi;
    if(iv_top(a) || iv_top(b) || !safe_add_i64(a.lo, b.lo, &lo) || !safe_add_i64(a.hi, b.hi, &hi)) {
        *exact = false;
        return IV_TOP;
    }
    return iv_make(lo, hi);
}
static Interval iv_sub(Interval a, Interval b, bool* exact) {
    int64_t lo, hi;
    if(iv_top(a) || iv_top(b) || !safe_sub_i64(a.lo, b.hi, &lo) || !safe_sub_i64(a.hi, b.lo, &hi)) {
        *exact = false;
        return IV_TOP;
    }
    return iv_make(lo, hi);
}
static Interval iv_mul(Interval a, Interval b, bool* exact) {
    const int64_t x[2] = {a.lo, a.hi}, y[2] = {b.lo, b.hi};
    int64_t lo = INT64_MAX, hi = INT64_MIN;
    if(iv_top(a) || iv_top(b)) {
        *exact = false;
        return IV_TOP;
    }
    for(int i = 0; i < 2; i++) {
        for(int j = 0; j < 2; j++) {
            int64_t p;
            if(!safe_mul_i64(x[i], y[j], &p)) {
                *exact = false;
                return IV_TOP;
            }
            if(p < lo) lo = p;
            if(p > hi) hi = p;
        }
    }
    return iv_make(lo, hi);
}
static int64_t floor_div_i64(int64_t a, int64_t d) { /* d > 0 */
    int64_t q = a / d;
    if((a % d != 0) && (a < 0)) q--;
    return q;
}
static int iv_bits(int64_t v) { /* bits needed for 0 <= v */
    int n = 0;
    while(v > 0) { n++; v >>= 1; }
    return n;
}

typedef struct RangeFacts {
    int k;       /* -1: no bound */
    bool nonneg; /* [0, 2^k) instead of within 2^k */
} RangeFacts;

static bool ranges_is_range_load(const JitInst* inst, uint32_t field) {
    return !inst->removed && inst->op == JIT_OP_RANGE_LOAD && (inst->imm.u32 & 0xFFu) == field &&
           ((inst->imm.u32 >> 8) & 0xFFu) == JIT_IMM_RANGE_KIND_RANGE;
}

/*
 * The bounds of a region's range loops (RANGE_BOUND with the loop's k, or a
 * virtual entry's marker, which a trial assumes placed: placing converts them
 * all). A virtual entry gives the header phis its computed states (a prologue's
 * start, step and count), whose own intervals say nothing; the bound checked
 * them, so a phi input that comes through an edge every path to which passes
 * the bound gets the interval a loaded state would.
 */
#define RANGES_MAX_BOUNDS 8
typedef struct RangeBounds {
    int count;
    JitBlockId block[RANGES_MAX_BOUNDS];
    JitValueId op[RANGES_MAX_BOUNDS][3]; /* current, step, count */
} RangeBounds;

static void ranges_collect_bounds(const JitRegion* region, RangeFacts facts, RangeBounds* out) {
    out->count = 0;
    if(facts.k < 0) return;
    c11__foreach(JitBlock, &region->blocks, block) {
        c11__foreach(JitInstId, &block->insts, id) {
            const JitInst* inst = jit_region_inst_const(region, *id);
            if(inst->removed || inst->op != JIT_OP_RANGE_BOUND || inst->operands.count != 3) continue;
            const uint32_t k = inst->imm.u32 & 0xFFu;
            if(k != (uint32_t)facts.k && k != JIT_RANGE_BOUND_UNPLACED) continue;
            if(out->count == RANGES_MAX_BOUNDS) return;
            const JitValueId* ops = jit_inst_operands(region, inst);
            out->block[out->count] = block->id;
            for(int j = 0; j < 3; j++) out->op[out->count][j] = ops[j];
            out->count++;
        }
    }
}

/* Every path into block `from` passes `target`: a chain of blocks with one
 * predecessor each and no entry from outside the region leads back to it. */
static bool ranges_passes(const JitRegion* region, JitBlockId from, JitBlockId target) {
    for(int depth = 0; depth < 8; depth++) {
        if(from == target) return true;
        const JitBlock* block = jit_region_block_const(region, from);
        if(block->predecessors.length != 1 || (block->flags & JIT_BLOCK_ENTRY) != 0 || from == region->entry_block)
            return false;
        from = c11__getitem(JitBlockId, &block->predecessors, 0);
    }
    return false;
}

/* The interval of phi input `v` arriving from block `pred`: `in`, narrowed to
 * a bounded state's when a bound checked `v` on every way there. */
static Interval ranges_phi_input(const JitRegion* region, const RangeBounds* bounds, const Interval* role,
                                 JitValueId v, JitBlockId pred, Interval in) {
    for(int b = 0; b < bounds->count; b++) {
        for(int j = 0; j < 3; j++) {
            if(bounds->op[b][j] != v || !ranges_passes(region, pred, bounds->block[b])) continue;
            if(!iv_set(in)) return in; /* not known yet */
            const Interval r = role[j];
            const Interval meet = iv_make(in.lo > r.lo ? in.lo : r.lo, in.hi < r.hi ? in.hi : r.hi);
            return iv_set(meet) ? meet : IV_UNSET; /* empty: the bound always exits there */
        }
    }
    return in;
}

/* The intervals of every value; `fits` marks checked ADD/SUB/MUL that cannot overflow. */
/* `assume` (NULL: none): per value, the k of a bound ranges_bound_invariants
 * considers placing on it (-1: none). */
static bool ranges_intervals(const JitRegion* region, RangeFacts facts, Interval* iv, bool* fits, const int8_t* assume) {
    for(int i = 0; i < region->values.length; i++) {
        const JitType t = jit_region_value_const(region, (JitValueId)i)->type.representation;
        iv[i] = (t == JIT_TYPE_I64 || t == JIT_TYPE_BOOL) ? IV_UNSET : IV_TOP;
    }
    uint8_t phi_changes[JIT_OPT_MAX_SCCP_VALUES];
    memset(phi_changes, 0, sizeof(uint8_t) * (size_t)region->values.length);
    const int64_t bound = facts.k >= 0 ? (INT64_C(1) << facts.k) : 0;
    const Interval yielded = facts.k < 0 ? IV_TOP : facts.nonneg ? iv_make(0, bound - 1) : iv_make(-bound, bound);
    /* Bounded phi inputs (ranges_phi_input): the block of each phi. */
    RangeBounds bounds;
    ranges_collect_bounds(region, facts, &bounds);
    static JitBlockId phi_block[JIT_OPT_MAX_SCCP_VALUES];
    const Interval role[3] = {yielded, facts.nonneg ? iv_make(1, bound - 1) : iv_make(-bound, bound),
                              iv_make(0, bound - 1)};
    if(bounds.count > 0) {
        c11__foreach(JitBlock, &region->blocks, block) {
            c11__foreach(JitInstId, &block->insts, id) {
                const JitInst* inst = jit_region_inst_const(region, *id);
                if(!inst->removed && inst->op == JIT_OP_PHI && inst->result != JIT_INVALID_VALUE)
                    phi_block[inst->result] = block->id;
            }
        }
    }
    bool changed;
    int rounds = 0;
    do {
        changed = false;
        c11__foreach(JitInst, &region->insts, inst) {
            if(inst->removed || inst->result == JIT_INVALID_VALUE || iv_top(iv[inst->result])) continue;
            const JitValueId* ops = jit_inst_operands(region, inst);
            const uint32_t n = inst->operands.count;
            Interval next = IV_TOP;
            bool exact = true;
            int64_t d;
            switch(inst->op) {
                case JIT_OP_CONST_I64: next = iv_make(inst->imm.i64, inst->imm.i64); break;
                case JIT_OP_CONST_BOOL: next = iv_make(0, 1); break;
                case JIT_OP_EQ_I64: case JIT_OP_NE_I64: case JIT_OP_LT_I64: case JIT_OP_LE_I64:
                case JIT_OP_GT_I64: case JIT_OP_GE_I64: case JIT_OP_NOT_BOOL:
                    next = inst->type.representation == JIT_TYPE_BOOL ? iv_make(0, 1) : IV_TOP;
                    break;
                case JIT_OP_ITEM_LENGTH: next = iv_make(0, INT32_MAX); break;
                case JIT_OP_INT_BOUND: {
                    const int64_t b = INT64_C(1) << (inst->imm.u32 & 0xFFu);
                    next = (inst->imm.u32 & 0x100u) ? iv_make(0, b - 1) : iv_make(-b, b - 1);
                    if(n == 1 && iv_set(iv[ops[0]]) && !iv_top(iv[ops[0]]) && iv[ops[0]].lo >= next.lo &&
                       iv[ops[0]].hi <= next.hi)
                        next = iv[ops[0]];
                    break;
                }
                case JIT_OP_RANGE_LOAD:
                    if(facts.k < 0 || !ranges_is_range_load(inst, inst->imm.u32 & 0xFFu)) break;
                    if((inst->imm.u32 & 0xFFu) == 0) next = yielded;                          /* current */
                    else if((inst->imm.u32 & 0xFFu) == 2) next = facts.nonneg ? iv_make(1, bound - 1) : iv_make(-bound, bound);
                    else if((inst->imm.u32 & 0xFFu) == 3) next = iv_make(0, bound - 1);     /* count */
                    break;
                case JIT_OP_PHI: {
                    Interval j = IV_UNSET;
                    const JitBlock* home = bounds.count > 0 ? jit_region_block_const(region, phi_block[inst->result]) : NULL;
                    for(uint32_t k = 0; k < n; k++) {
                        Interval in = iv[ops[k]];
                        if(home != NULL && k < (uint32_t)home->predecessors.length)
                            in = ranges_phi_input(region, &bounds, role, ops[k],
                                                  c11__getitem(JitBlockId, &home->predecessors, (int)k), in);
                        j = iv_join(j, in);
                    }
                    if(!iv_set(j)) continue;
                    next = j;
                    break;
                }
                case JIT_OP_ADD_I64: case JIT_OP_SUB_I64: case JIT_OP_MUL_I64: {
                    if(n != 2 || !iv_set(iv[ops[0]]) || !iv_set(iv[ops[1]])) continue;
                    if(inst->op == JIT_OP_ADD_I64 && facts.k >= 0 &&
                       (inst->imm.u32 == JIT_IMM_INT_RANGE_STEP ||
                        (inst->imm.u32 == JIT_IMM_INT_WRAPS && inst->aux == JIT_AUX_RANGE_ADVANCE))) {
                        next = yielded; /* every advance lands on a yielded value or one past the end */
                        break;
                    }
                    next = inst->op == JIT_OP_ADD_I64 ? iv_add(iv[ops[0]], iv[ops[1]], &exact)
                           : inst->op == JIT_OP_SUB_I64 ? iv_sub(iv[ops[0]], iv[ops[1]], &exact)
                                                        : iv_mul(iv[ops[0]], iv[ops[1]], &exact);
                    break;
                }
                case JIT_OP_NEG_I64:
                    if(n != 1 || !iv_set(iv[ops[0]])) continue;
                    if(!iv_top(iv[ops[0]]) && iv[ops[0]].lo > INT64_MIN) next = iv_make(-iv[ops[0]].hi, -iv[ops[0]].lo);
                    break;
                case JIT_OP_AND_I64:
                    if(n != 2 || !iv_set(iv[ops[0]]) || !iv_set(iv[ops[1]])) continue;
                    if(iv[ops[0]].lo >= 0 && iv[ops[1]].lo >= 0)
                        next = iv_make(0, iv[ops[0]].hi < iv[ops[1]].hi ? iv[ops[0]].hi : iv[ops[1]].hi);
                    else if(iv[ops[0]].lo >= 0) next = iv_make(0, iv[ops[0]].hi);
                    else if(iv[ops[1]].lo >= 0) next = iv_make(0, iv[ops[1]].hi);
                    break;
                case JIT_OP_OR_I64: case JIT_OP_XOR_I64:
                    if(n != 2 || !iv_set(iv[ops[0]]) || !iv_set(iv[ops[1]])) continue;
                    if(iv[ops[0]].lo >= 0 && iv[ops[1]].lo >= 0 && !iv_top(iv[ops[0]]) && !iv_top(iv[ops[1]])) {
                        const int bits = iv_bits(iv[ops[0]].hi > iv[ops[1]].hi ? iv[ops[0]].hi : iv[ops[1]].hi);
                        next = iv_make(0, bits >= 63 ? INT64_MAX : (INT64_C(1) << bits) - 1);
                    }
                    break;
                case JIT_OP_SHR_I64:
                    if(n != 2 || !iv_set(iv[ops[0]])) continue;
                    if(iv[ops[0]].lo >= 0 && const_i64(region, ops[1], &d) && d >= 0 && d < 64)
                        next = iv_make(iv[ops[0]].lo >> d, iv[ops[0]].hi >> d);
                    break;
                case JIT_OP_DIV_I64:
                    if(n < 2 || !iv_set(iv[ops[0]])) continue;
                    if(!iv_top(iv[ops[0]]) && const_i64(region, ops[1], &d) && d > 0)
                        next = iv_make(floor_div_i64(iv[ops[0]].lo, d), floor_div_i64(iv[ops[0]].hi, d));
                    break;
                case JIT_OP_MOD_I64:
                    if(n < 2) break;
                    if(const_i64(region, ops[1], &d) && d > 0) next = iv_make(0, d - 1);
                    break;
                default: break;
            }
            if(assume != NULL && assume[inst->result] >= 0) {
                const int64_t b = INT64_C(1) << assume[inst->result];
                next = iv_make(-b, b - 1);
            }
            if(fits != NULL &&
               (inst->op == JIT_OP_ADD_I64 || inst->op == JIT_OP_SUB_I64 || inst->op == JIT_OP_MUL_I64))
                fits[inst->result] = exact && !iv_top(next);
            if(iv_equal(next, iv[inst->result])) continue;
            if(inst->op == JIT_OP_PHI && iv_set(iv[inst->result]) && ++phi_changes[inst->result] >= 3) next = IV_TOP;
            iv[inst->result] = next;
            changed = true;
        }
    } while(changed && ++rounds < 64);
    return !changed;
}

/* The checked additions, subtractions and multiplications that cannot overflow. */
static int ranges_removable(const JitRegion* region, const bool* fits) {
    int count = 0;
    c11__foreach(JitInst, &region->insts, inst) {
        if(inst->removed || inst->result == JIT_INVALID_VALUE) continue;
        if((inst->op == JIT_OP_ADD_I64 || inst->op == JIT_OP_SUB_I64 || inst->op == JIT_OP_MUL_I64) &&
           inst->imm.u32 != JIT_IMM_INT_WRAPS && fits[inst->result])
            count++;
    }
    return count;
}

/* The region's range loop: its bound if already guarded (k), else whether one
 * could be placed (every entry loads a range, hint: all count up from >= 0). */
static bool ranges_range_loop(const JitRegion* region, RangeFacts* existing, bool* hint) {
    existing->k = -1;
    existing->nonneg = false;
    *hint = true;
    bool any = false;
    c11__foreach(JitInst, &region->insts, inst) {
        if(inst->removed) continue;
        if(inst->op == JIT_OP_RANGE_BOUND && (inst->imm.u32 & 0xFFu) == JIT_RANGE_BOUND_UNPLACED) {
            /* A virtual entry (its states computed): an entry like the loads. */
            any = true;
            if((inst->imm.u32 & 0x100u) == 0) *hint = false;
        } else if(inst->op == JIT_OP_RANGE_BOUND) {
            existing->k = (int)(inst->imm.u32 & 0xFFu);
            existing->nonneg = (inst->imm.u32 & 0x100u) != 0;
        } else if(ranges_is_range_load(inst, 0)) {
            any = true;
            if((inst->imm.u32 & JIT_IMM_RANGE_HINT_NONNEG) == 0) *hint = false;
        }
    }
    return any;
}

/* Every virtual entry's marker made a bound with the loop's k. */
static bool ranges_convert_markers(JitRegion* region, RangeFacts facts) {
    bool placed = false;
    c11__foreach(JitInst, &region->insts, marker) {
        if(marker->removed || marker->op != JIT_OP_RANGE_BOUND ||
           (marker->imm.u32 & 0xFFu) != JIT_RANGE_BOUND_UNPLACED)
            continue;
        marker->imm.u32 = (uint32_t)facts.k | (facts.nonneg ? 0x100u : 0u);
        placed = true;
    }
    return placed;
}

/* RANGE_BOUND after each entry's three loads, and on every virtual entry's
 * marker: then every value a range loop yields came through a bound, which
 * the interval of its advance (JIT_IMM_INT_RANGE_STEP) relies on. */
static bool ranges_place_bounds(JitRegion* region, RangeFacts facts) {
    bool placed = ranges_convert_markers(region, facts);
    for(int b = 0; b < region->blocks.length; b++) {
        JitBlock* block = jit_region_block(region, (JitBlockId)b);
        JitValueId field[4] = {JIT_INVALID_VALUE, JIT_INVALID_VALUE, JIT_INVALID_VALUE, JIT_INVALID_VALUE};
        int last = -1;
        uint32_t aux = 0;
        JitSourceLocation source = {0};
        JitStateId state = JIT_INVALID_STATE;
        for(int i = 0; i < block->insts.length; i++) {
            const JitInst* inst = jit_region_inst_const(region, c11__getitem(JitInstId, &block->insts, i));
            if(inst->removed || inst->op != JIT_OP_RANGE_LOAD || !ranges_is_range_load(inst, inst->imm.u32 & 0xFFu))
                continue;
            field[inst->imm.u32 & 0xFFu] = inst->result;
            last = i;
            aux = inst->aux;
            source = inst->source;
            state = inst->resume_state; /* an inner loop's preheader resumes with its pending values */
        }
        if(last < 0 || field[0] == JIT_INVALID_VALUE || field[2] == JIT_INVALID_VALUE || field[3] == JIT_INVALID_VALUE)
            continue;
        const JitValueId operands[3] = {field[0], field[2], field[3]};
        JitImmediate imm = {.u32 = (uint32_t)facts.k | (facts.nonneg ? 0x100u : 0u)};
        /* Emit at the block's end, then move it right after the loads. */
        const JitInstId term = c11_vector__back(JitInstId, &block->insts);
        block->insts.length--;
        JitBuilder builder;
        jit_builder_init(&builder, region, (JitBlockId)b);
        jit_builder_set_source(&builder, source.bytecode_ip, source.line);
        const JitInstId id = jit_builder_emit(&builder, JIT_OP_RANGE_BOUND, jit_type_unknown(JIT_TYPE_VOID), operands, 3,
                                              imm, aux);
        jit_region_inst(region, id)->resume_state = state;
        block = jit_region_block(region, (JitBlockId)b);
        block->insts.length--;
        FrontendArena* arena = region->use_scratch ? &region->scratch : NULL;
        jit_scratch_insert(JitInstId, arena, &block->insts, last + 1, id);
        jit_scratch_push(JitInstId, arena, &block->insts, term);
        placed = true;
    }
    return placed;
}

/* How often block `b` runs for ranges_bound_invariants: its frequency inside a
 * cycle, once per entry outside every one (memo: -1 not known, 0/1). */
static uint32_t ranges_block_runs(const JitRegion* region, JitBlockId b, int8_t* cyclic) {
    if(cyclic[b] < 0) {
        bool seen[JIT_OPT_MAX_BLOCKS] = {false};
        JitBlockId work[JIT_OPT_MAX_BLOCKS];
        int count = 0;
        cyclic[b] = 0;
        c11__foreach(JitBlockId, &jit_region_block_const(region, b)->successors, succ) {
            if(!seen[*succ]) { seen[*succ] = true; work[count++] = *succ; }
        }
        while(count > 0) {
            const JitBlockId x = work[--count];
            if(x == b) { cyclic[b] = 1; break; }
            c11__foreach(JitBlockId, &jit_region_block_const(region, x)->successors, succ) {
                if(!seen[*succ]) { seen[*succ] = true; work[count++] = *succ; }
            }
        }
    }
    return cyclic[b] ? jit_region_block_const(region, b)->frequency : 1u;
}

/* A checked addition, subtraction or multiplication of ints. */
static bool ranges_checked(const JitInst* inst) {
    return !inst->removed && inst->result != JIT_INVALID_VALUE && inst->imm.u32 != JIT_IMM_INT_WRAPS &&
           (inst->op == JIT_OP_ADD_I64 || inst->op == JIT_OP_SUB_I64 || inst->op == JIT_OP_MUL_I64) &&
           inst->type.representation == JIT_TYPE_I64;
}

/* The bounds one trial of ranges_bound_invariants may place: a read beyond
 * them stays unbounded. */
#define RANGES_MAX_CANDIDATES 16

typedef struct RangeTrial {
    const JitRegion* region;
    RangeFacts facts;
    const bool* fits;       /* what is proven without any bound */
    const JitBlockId* home; /* per instruction: its block */
    int8_t* cyclic;         /* ranges_block_runs's memo */
    int8_t* assume;         /* per value: the k of the bound tried on it, -1 none */
    Interval* iv;           /* the trial's intervals */
    bool* trial_fits;
} RangeTrial;

/* The intervals with the bounds `assume` holds, and how often the checks run
 * that they prove and `fits` did not. False: the intervals did not settle. */
static bool ranges_trial_run(RangeTrial* t, uint64_t* gain) {
    const JitRegion* region = t->region;
    memset(t->trial_fits, 0, sizeof(bool) * (size_t)region->values.length);
    if(!ranges_intervals(region, t->facts, t->iv, t->trial_fits, t->assume)) return false;
    *gain = 0;
    for(int i = 0; i < region->insts.length; i++) {
        const JitInst* inst = jit_region_inst_const(region, (JitInstId)i);
        if(ranges_checked(inst) && !t->fits[inst->result] && t->trial_fits[inst->result] &&
           t->home[i] != JIT_INVALID_BLOCK)
            *gain += ranges_block_runs(region, t->home[i], t->cyclic);
    }
    return true;
}

/*
 * A bound on `v`, read on the way into a loop, is checked again on every
 * later way in (after a poll, a guard's exit and the trips the interpreter
 * ran): the read then gives what the loop has made of the register. So what
 * the bound says of `v` must go on being true of every phi `v` flows into
 * (through other phis too), by the trial's intervals. It is not of an
 * accumulator's (its phi grows whatever its first value: the bound proves
 * nothing there either), nor of a value the loop masks to more bits than k:
 * either would pass on the first entry and fail on every one after the first
 * poll. Nor of a join with a larger value, where the bound is of no use.
 */
static bool ranges_bound_kept(RangeTrial* t, JitValueId v, int k) {
    const JitRegion* region = t->region;
    const int64_t bound = INT64_C(1) << k;
    static bool carries[JIT_OPT_MAX_SCCP_VALUES]; /* `v`, and the phis it flows into */
    memset(carries, 0, sizeof(bool) * (size_t)region->values.length);
    carries[v] = true;
    for(bool grew = true; grew;) {
        grew = false;
        for(int i = 0; i < region->insts.length; i++) {
            const JitInst* phi = jit_region_inst_const(region, (JitInstId)i);
            if(phi->removed || phi->op != JIT_OP_PHI || phi->result == JIT_INVALID_VALUE || carries[phi->result] ||
               t->home[i] == JIT_INVALID_BLOCK)
                continue;
            const JitValueId* ops = jit_inst_operands(region, phi);
            bool takes = false;
            for(uint32_t n = 0; n < phi->operands.count && !takes; n++) takes = carries[ops[n]];
            if(!takes) continue;
            const Interval now = t->iv[phi->result];
            if(iv_set(now) && (now.lo < -bound || now.hi > bound - 1)) return false;
            carries[phi->result] = true;
            grew = true;
        }
    }
    return true;
}

/*
 * Ints read on the way into a loop (a frame register's guard, which LICM has
 * taken out of the loop: an outer loop's variable) that the loop's checked
 * arithmetic uses, directly or through a phi of the loop's entries: a bound
 * right after each read (INT_BOUND, exiting as the read would) can prove
 * that arithmetic unable to overflow (i + j - 1, with j a bounded range's
 * value). `fits`: what the current facts prove already. A bound leaves as
 * its read does: with the read's resume state, or with none from the read's
 * pc (a guard LICM moved to an entry restarts the interpreter there).
 *
 * Every bound answers for itself. The loop must keep its int within it
 * (ranges_bound_kept): the entry after the first poll would fail otherwise.
 * And the checks that go only because it is there, the other bounds placed,
 * must run more often than its own check does (block frequencies): a read
 * that feeds arithmetic its bound does not prove gets none, whatever the
 * others gain. k is the widest of 24, 27, 30 that proves the most. A bound
 * that fails when the code runs asks for the code without any
 * (JitRegion::int_bounds_off): an int may be large for good reasons.
 */
static bool ranges_bound_invariants(JitRegion* region, RangeFacts facts, const Interval* known, const bool* fits) {
    const int nvalues = region->values.length;
    if(region->int_bounds_off || nvalues > JIT_OPT_MAX_SCCP_VALUES || region->insts.length > JIT_OPT_MAX_LICM_INSTS)
        return false;
    /* Anything to do? A checked operation not proven, fed by an int read of
     * unknown size (directly or through a phi). Most regions have none. */
    bool any = false;
    for(int i = 0; i < region->insts.length && !any; i++) {
        const JitInst* inst = jit_region_inst_const(region, (JitInstId)i);
        if(!ranges_checked(inst) || fits[inst->result]) continue;
        const JitValueId* ops = jit_inst_operands(region, inst);
        for(uint32_t n = 0; n < inst->operands.count && !any; n++) {
            const JitInst* def = defining_inst(region, ops[n]);
            if(def == NULL) continue;
            if(def->op == JIT_OP_GUARDED_REG) any = iv_top(known[ops[n]]);
            else if(def->op == JIT_OP_PHI) {
                const JitValueId* phi_ops = jit_inst_operands(region, def);
                for(uint32_t k = 0; k < def->operands.count && !any; k++) {
                    const JitInst* leaf = defining_inst(region, phi_ops[k]);
                    any = leaf != NULL && leaf->op == JIT_OP_GUARDED_REG && iv_top(known[phi_ops[k]]);
                }
            }
        }
    }
    if(!any) return false;
    static JitBlockId home[JIT_OPT_MAX_LICM_INSTS];
    for(int i = 0; i < region->insts.length; i++) home[i] = JIT_INVALID_BLOCK;
    c11__foreach(JitBlock, &region->blocks, block) {
        c11__foreach(JitInstId, &block->insts, id) home[*id] = block->id;
    }
    const int nblocks = region->blocks.length;
    if(nblocks > JIT_OPT_MAX_BLOCKS) return false;
    /* How often a block runs: its frequency, or once per entry outside every
     * cycle (a side entry's blocks carry the frequency of the loop they enter).
     * Found for the blocks asked about only. */
    int8_t cyclic[JIT_OPT_MAX_BLOCKS];
    memset(cyclic, -1, sizeof(cyclic));
#define RANGES_RUNS(b) ranges_block_runs(region, (b), cyclic)
    static int8_t assume[JIT_OPT_MAX_SCCP_VALUES];
    memset(assume, -1, (size_t)nvalues);
    static Interval iv[JIT_OPT_MAX_SCCP_VALUES];
    static bool trial_fits[JIT_OPT_MAX_SCCP_VALUES];
    JitValueId candidate[RANGES_MAX_CANDIDATES];
    uint32_t check_runs[RANGES_MAX_CANDIDATES]; /* how often each one's bound would run */
    int candidates = 0;
    uint64_t most = 0;
    uint32_t cheapest = UINT32_MAX;
    for(int i = 0; i < region->insts.length; i++) {
        const JitInst* inst = jit_region_inst_const(region, (JitInstId)i);
        if(!ranges_checked(inst) || fits[inst->result] || home[i] == JIT_INVALID_BLOCK) continue;
        const JitValueId* ops = jit_inst_operands(region, inst);
        bool fed = false;
        uint32_t runs = 0;
        for(uint32_t n = 0; n < inst->operands.count; n++) {
            JitValueId leaves[1 + 16];
            int leaf_count = 0;
            leaves[leaf_count++] = ops[n];
            const JitInst* def = defining_inst(region, ops[n]);
            if(def != NULL && def->op == JIT_OP_PHI && def->operands.count <= 16) {
                const JitValueId* phi_ops = jit_inst_operands(region, def);
                for(uint32_t k = 0; k < def->operands.count; k++) leaves[leaf_count++] = phi_ops[k];
            }
            for(int l = 0; l < leaf_count; l++) {
                const JitValueId v = leaves[l];
                const JitInstId d = jit_region_value_const(region, v)->def;
                if(d >= (JitInstId)region->insts.length || home[d] == JIT_INVALID_BLOCK) continue;
                const JitInst* read = jit_region_inst_const(region, d);
                if(read->removed || read->op != JIT_OP_GUARDED_REG || read->type.representation != JIT_TYPE_I64 ||
                   !iv_top(known[v]))
                    continue;
                if(runs == 0) runs = RANGES_RUNS(home[i]);
                const uint32_t read_runs = RANGES_RUNS(home[d]);
                if(read_runs >= runs) continue;
                if(assume[v] >= 0) {
                    fed = true;
                    continue;
                }
                if(candidates == RANGES_MAX_CANDIDATES) continue;
                fed = true;
                assume[v] = 0;
                candidate[candidates] = v;
                check_runs[candidates++] = read_runs;
                if(read_runs < cheapest) cheapest = read_runs;
            }
        }
        if(fed) most += runs;
    }
    /* At best every check they feed goes: not worth one bound otherwise. */
    if(candidates == 0 || most <= cheapest) return false;
    RangeTrial trial = {region, facts, fits, home, cyclic, assume, iv, trial_fits};
#define RANGES_ASSUME(set, k)                                                                      \
    for(int c = 0; c < candidates; c++) assume[candidate[c]] = (((set) >> c) & 1u) != 0 ? (int8_t)(k) : (int8_t)-1
    /* The tightest bound on all of them proves the most any choice can
     * (a wider one, or fewer of them, never proves more): one trial settles
     * the regions where no bound pays, which is most of them. */
    uint32_t live = (UINT32_C(1) << candidates) - 1u;
    uint64_t top;
    RANGES_ASSUME(live, 24);
    if(!ranges_trial_run(&trial, &top) || top <= cheapest) return false;
    /* The widest k that proves the most, the bounds the loop does not keep
     * left out (out for a wide k: out for the tighter ones). */
    static const int8_t trials[] = {30, 27, 24};
    int8_t best_k = -1;
    uint64_t best_gain = 0;
    uint32_t best_live = 0;
    for(size_t t = 0; t < sizeof(trials) / sizeof(trials[0]) && live != 0; t++) {
        uint64_t gain = 0;
        bool settled;
        for(;;) {
            RANGES_ASSUME(live, trials[t]);
            settled = ranges_trial_run(&trial, &gain);
            if(!settled) break;
            uint32_t kept = live;
            for(int c = 0; c < candidates; c++)
                if(((live >> c) & 1u) != 0 && !ranges_bound_kept(&trial, candidate[c], trials[t])) kept &= ~(UINT32_C(1) << c);
            if(kept == live) break;
            live = kept;
            gain = 0;
            if(live == 0) break;
        }
        if(!settled) break;
        if(gain > best_gain) {
            best_gain = gain;
            best_k = trials[t];
            best_live = live;
        }
        if(best_gain == top) break;
    }
    if(best_k < 0) return false;
    /* Each bound for itself: what goes on being proven without it? Until
     * none goes (one fewer changes what the others are for). */
    live = best_live;
    for(bool changed = true; changed && live != 0;) {
        changed = false;
        RANGES_ASSUME(live, best_k);
        if(!ranges_trial_run(&trial, &best_gain)) return false;
        for(int c = 0; c < candidates; c++) {
            if(((live >> c) & 1u) == 0 || ranges_bound_kept(&trial, candidate[c], best_k)) continue;
            live &= ~(UINT32_C(1) << c);
            changed = true;
        }
        if(changed) continue;
        for(int c = 0; c < candidates; c++) {
            if(((live >> c) & 1u) == 0) continue;
            uint64_t without;
            assume[candidate[c]] = -1;
            if(!ranges_trial_run(&trial, &without)) return false;
            if(without < best_gain && best_gain - without > check_runs[c]) {
                assume[candidate[c]] = best_k;
                continue;
            }
            live &= ~(UINT32_C(1) << c);
            best_gain = without;
            changed = true;
        }
    }
    uint64_t cost = 0;
    for(int c = 0; c < candidates; c++)
        if(((live >> c) & 1u) != 0) cost += check_runs[c];
    if(live == 0 || best_gain <= cost) return false;
    RANGES_ASSUME(live, best_k);
#undef RANGES_ASSUME
    /* A bound after each read; the instructions use it, the states keep the
     * read (the same value, and the bound's own exit comes before it). */
    for(int v = 0; v < nvalues; v++) {
        if(assume[v] < 0) continue;
        const JitInstId d = jit_region_value_const(region, (JitValueId)v)->def;
        const JitBlockId b = home[d];
        JitBlock* block = jit_region_block(region, b);
        int pos = -1;
        for(int i = 0; i < block->insts.length && pos < 0; i++)
            if(c11__getitem(JitInstId, &block->insts, i) == d) pos = i;
        if(pos < 0 || block->insts.length == 0) continue;
        const JitInst* read = jit_region_inst_const(region, d);
        const JitSourceLocation source = read->source;
        const JitStateId state = read->resume_state;
        const JitTypeInfo type = read->type;
        const JitInstId term = c11_vector__back(JitInstId, &block->insts);
        block->insts.length--;
        JitBuilder builder;
        jit_builder_init(&builder, region, b);
        jit_builder_set_source(&builder, source.bytecode_ip, source.line);
        const JitValueId operand = (JitValueId)v;
        JitImmediate imm = {.u32 = (uint32_t)best_k};
        const JitValueId bounded = jit_builder_emit_value(&builder, JIT_OP_INT_BOUND, type, &operand, 1, imm, 0);
        const JitInstId bound_id = jit_region_value_const(region, bounded)->def;
        jit_region_inst(region, bound_id)->resume_state = state;
        block = jit_region_block(region, b);
        block->insts.length--;
        FrontendArena* arena = region->use_scratch ? &region->scratch : NULL;
        jit_scratch_insert(JitInstId, arena, &block->insts, pos + 1, bound_id);
        jit_scratch_push(JitInstId, arena, &block->insts, term);
        c11__foreach(JitInst, &region->insts, use) {
            if(use->removed || use == jit_region_inst(region, bound_id)) continue;
            JitValueId* uops = use->operands.count == 0 ? NULL : c11__at(JitValueId, &region->operands, use->operands.offset);
            for(uint32_t n = 0; n < use->operands.count; n++)
                if(uops[n] == operand) uops[n] = bounded;
        }
    }
    jit_region_recompute_uses(region);
    return true;
#undef RANGES_RUNS
}

bool jit_opt_integer_ranges(JitRegion* region) {
    bool changed = false;
    if(region->values.length <= JIT_OPT_MAX_SCCP_VALUES) {
        static Interval iv[JIT_OPT_MAX_SCCP_VALUES];
        static bool fits[JIT_OPT_MAX_SCCP_VALUES];
        bool nonneg[JIT_OPT_MAX_SCCP_VALUES];
        ranges_nonneg(region, nonneg);
        RangeFacts facts;
        bool hint;
        const bool range_loop = ranges_range_loop(region, &facts, &hint);
        if(region->range_nonneg_off) hint = false;
        /* Bounds an earlier run placed: a marker left unplaced (none should be)
         * is bounded like them, as the intervals below take it to be. */
        if(range_loop && facts.k >= 0 && ranges_convert_markers(region, facts)) changed = true;
        memset(fits, 0, sizeof(bool) * (size_t)region->values.length);
        bool have = ranges_intervals(region, facts, iv, fits, NULL);
        if(range_loop && facts.k < 0 && have && !region->range_bounds_off) {
            /* Would a bound on the range remove checks? The largest k that
             * removes as many as the smallest. */
            const int base = ranges_removable(region, fits);
            static const int candidates[] = {30, 27, 24};
            int best_k = -1, best = base;
            for(size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
                RangeFacts trial = {candidates[i], hint};
                memset(fits, 0, sizeof(bool) * (size_t)region->values.length);
                if(!ranges_intervals(region, trial, iv, fits, NULL)) continue;
                const int removed = ranges_removable(region, fits);
                if(removed > best) {
                    best = removed;
                    best_k = candidates[i];
                }
            }
            if(best_k >= 0) {
                facts.k = best_k;
                facts.nonneg = hint;
                if(ranges_place_bounds(region, facts)) changed = true;
                else facts.k = -1;
            }
            memset(fits, 0, sizeof(bool) * (size_t)region->values.length);
            have = ranges_intervals(region, facts, iv, fits, NULL);
        }
        if(have && ranges_bound_invariants(region, facts, iv, fits)) {
            changed = true;
            memset(fits, 0, sizeof(bool) * (size_t)region->values.length);
            have = ranges_intervals(region, facts, iv, fits, NULL);
        }
        if(have && region->values.length <= JIT_OPT_MAX_SCCP_VALUES) {
            for(int i = 0; i < region->values.length; i++)
                if(iv_set(iv[i]) && iv[i].lo >= 0) nonneg[i] = true;
        }
        c11__foreach(JitInst, &region->insts, inst) {
            if(inst->removed || inst->operands.count < 1 || inst->result == JIT_INVALID_VALUE) continue;
            const JitValueId* ops = jit_inst_operands(region, inst);
            if(have && (inst->op == JIT_OP_ADD_I64 || inst->op == JIT_OP_SUB_I64 || inst->op == JIT_OP_MUL_I64) &&
               inst->imm.u32 != JIT_IMM_INT_WRAPS && fits[inst->result] &&
               inst->type.representation == JIT_TYPE_I64) {
                /* A range's advance stays one for the next round's intervals. */
                if(inst->imm.u32 == JIT_IMM_INT_RANGE_STEP) inst->aux = JIT_AUX_RANGE_ADVANCE;
                inst->imm.u32 = JIT_IMM_INT_WRAPS;
                inst->resume_state = JIT_INVALID_STATE;
                changed = true;
            } else if(have && inst->op == JIT_OP_NEG_I64 && inst->operands.count == 1 && inst->imm.u32 == 0 &&
                      inst->type.representation == JIT_TYPE_I64 && iv_set(iv[ops[0]]) && iv[ops[0]].lo > INT64_MIN) {
                inst->imm.u32 = JIT_IMM_INT_WRAPS; /* never INT64_MIN: no overflow exit */
                inst->resume_state = JIT_INVALID_STATE;
                changed = true;
            } else if((inst->op == JIT_OP_DIV_I64 || inst->op == JIT_OP_MOD_I64) && inst->operands.count >= 2) {
                uint32_t facts = 0;
                int64_t d;
                if(nonneg[ops[0]]) facts |= JIT_IMM_DIV_LHS_NONNEG | JIT_IMM_DIV_LHS_NOT_MIN;
                if(const_i64(region, ops[1], &d)) {
                    if(d > 0) facts |= JIT_IMM_DIV_RHS_POSITIVE;
                    if(d != 0) facts |= JIT_IMM_DIV_RHS_NONZERO;
                    if(d != INT64_MIN) facts |= JIT_IMM_DIV_RHS_NOT_MIN;
                } else if(have) {
                    const Interval r = iv[ops[1]];
                    if(iv_set(r) && r.lo >= 1) facts |= JIT_IMM_DIV_RHS_POSITIVE | JIT_IMM_DIV_RHS_NONZERO;
                    if(iv_set(r) && (r.lo > 0 || r.hi < 0)) facts |= JIT_IMM_DIV_RHS_NONZERO;
                    if(iv_set(r) && r.lo > INT64_MIN) facts |= JIT_IMM_DIV_RHS_NOT_MIN;
                }
                if(have && iv_set(iv[ops[0]]) && iv[ops[0]].lo > INT64_MIN) facts |= JIT_IMM_DIV_LHS_NOT_MIN;
                if((inst->imm.u32 | facts) != inst->imm.u32) inst->imm.u32 |= facts;
            } else if(inst->op == JIT_OP_ITEM_ADDR && nonneg[ops[0]] &&
                      (inst->imm.u32 & JIT_IMM_ITEM_INDEX_NONNEG) == 0 &&
                      jit_region_value_const(region, ops[0])->type.representation == JIT_TYPE_I64) {
                inst->imm.u32 |= JIT_IMM_ITEM_INDEX_NONNEG;
            }
        }
    }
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

/* Two phis of one block with the same operands are one value. */
static bool phi_dedupe(JitRegion* region) {
    bool changed = false;
    c11__foreach(JitBlock, &region->blocks, block) {
        for(int i = 0; i < block->insts.length; i++) {
            JitInst* a = jit_region_inst(region, c11__getitem(JitInstId, &block->insts, i));
            if(a->removed || a->op != JIT_OP_PHI || a->result == JIT_INVALID_VALUE) continue;
            for(int j = i + 1; j < block->insts.length; j++) {
                JitInst* b = jit_region_inst(region, c11__getitem(JitInstId, &block->insts, j));
                if(b->removed || b->op != JIT_OP_PHI || b->result == JIT_INVALID_VALUE ||
                   b->operands.count != a->operands.count || !jit_type_equal(a->type, b->type))
                    continue;
                const JitValueId* ao = jit_inst_operands(region, a);
                const JitValueId* bo = jit_inst_operands(region, b);
                bool same = true;
                for(uint32_t k = 0; k < a->operands.count && same; k++)
                    same = ao[k] == bo[k] || (ao[k] == a->result && bo[k] == b->result);
                if(!same) continue;
                changed |= replace_and_remove(region, b, a->result);
                a = jit_region_inst(region, c11__getitem(JitInstId, &block->insts, i));
            }
        }
    }
    return changed;
}

bool jit_opt_phi_simplify(JitRegion* region) {
    bool changed = phi_dedupe(region);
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
 * valid. CHECK_TYPE stays where it is; a frame-register guard moves when the
 * loop leaves its register alone (licm_guarded_candidate).
 */
/*
 * What a loop (or the path from the region entry to a preheader) does that
 * matters to hoisting. `heap_dirty`: something may have changed an object's
 * fields or a container's header (calls, allocations, barriers, heap writes
 * other than list items, instance slots and iterators). `restartable`:
 * re-running it from the region's entry pc in the interpreter is harmless (no
 * calls, allocations, barriers, heap writes other than list items; frame
 * register writes recompute the same values). `regs`: frame registers
 * written. `fields`: the field plans FIELD_STORE wrote (an instance slot:
 * the same plan's typed LOAD_FIELD is all that reads it).
 */
#define LICM_MAX_FIELD_STORES 8
typedef struct LicmEffects {
    bool heap_dirty;
    bool restartable;
    bool runtime_dirty; /* a write to runtime state other than a frame register */
    bool item_stores;   /* a list item was written (repeating it is not harmless: a swap) */
    uint64_t regs[4];
    uint32_t fields[LICM_MAX_FIELD_STORES];
    int field_count;
} LicmEffects;

static void licm_effects_init(LicmEffects* e) {
    e->heap_dirty = false;
    e->restartable = true;
    e->runtime_dirty = false;
    e->item_stores = false;
    memset(e->regs, 0, sizeof(e->regs));
    e->field_count = 0;
}

/* The field plan a FIELD_STORE writes, or a LOAD_FIELD reads. */
static uint32_t field_plan(const JitInst* inst) { return (uint32_t)(inst->imm.u64 & 0xFFFFFFFFu); }

/* Does FIELD_STORE `store` write what LOAD_FIELD `load` reads? Only a typed
 * load of the same plan: an object has one shape and a plan names one slot
 * of one shape, so another plan's slot is another slot or another object;
 * the slot's address (no type) and the object's checks read no slot. */
static bool field_store_clobbers(const JitInst* store, const JitInst* load) {
    return load->op == JIT_OP_LOAD_FIELD && JIT_IMM_FIELD_TYPE(load->imm.u64) != 0 &&
           field_plan(load) == field_plan(store);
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
        if(inst->op == JIT_OP_ITEM_STORE) {
            e->item_stores = true;
            continue;
        }
        if(inst->op == JIT_OP_FIELD_STORE) {
            /* One instance slot; running it twice is not harmless (x.n = x.n + 1). */
            const uint32_t plan = field_plan(inst);
            bool known = false;
            for(int i = 0; i < e->field_count; i++) known |= e->fields[i] == plan;
            if(!known && e->field_count == LICM_MAX_FIELD_STORES) e->heap_dirty = true;
            else if(!known) e->fields[e->field_count++] = plan;
            e->restartable = false;
            continue;
        }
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

/* The loop writes the slot a typed LOAD_FIELD reads. */
static bool licm_field_stored(const JitInst* inst, const LicmEffects* loop) {
    if(JIT_IMM_FIELD_TYPE(inst->imm.u64) == 0) return false;
    for(int i = 0; i < loop->field_count; i++)
        if(loop->fields[i] == field_plan(inst)) return true;
    return false;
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
 * state, like the entry checks), or through the state the builder left on
 * the way into the loop (licm_entry_state). A guard that would never have run
 * (its path untaken) may then fail spuriously; the region is re-entered after
 * the interpreter's iteration and the usual exit counters cap the cost.
 *
 * Checked integer arithmetic reads nothing. LOAD_FIELD and ITEM_DATA read a
 * frame register (or a pointer operand) and an object's fields / a
 * container's header, invariant when the loop writes no object (but list
 * items, or other instance slots than the one read) and leaves that register
 * alone; the collector runs only at interpreter safepoints, so an object
 * pointer kept across iterations stays valid.
 */
static bool licm_guarded_candidate(const JitInst* inst, const LicmEffects* loop) {
    if(inst->removed || inst->result == JIT_INVALID_VALUE || inst->resume_state == JIT_INVALID_STATE)
        return false;
    switch(inst->op) {
        case JIT_OP_ADD_I64: case JIT_OP_SUB_I64: case JIT_OP_MUL_I64:
            return inst->effects == JIT_EFFECT_NONE;
        case JIT_OP_LOAD_FIELD:
            /* Of a register, or of an object's storage (an invariant operand). */
            return !loop->heap_dirty && inst->type.representation != JIT_TYPE_VOID &&
                   (inst->operands.count != 0 || licm_receiver_stable(inst, loop)) && !licm_field_stored(inst, loop);
        case JIT_OP_OBJECT_SLOTS:
            /* No slot store changes an object's class, shape or storage. Of
             * a register, or of an object's words (invariant operands; the
             * shape constant is an operand of both forms). */
            return !loop->heap_dirty && (inst->operands.count >= 2 || licm_receiver_stable(inst, loop));
        case JIT_OP_ITEM_DATA:
            return !loop->heap_dirty && (inst->operands.count != 0 || licm_receiver_stable(inst, loop));
        case JIT_OP_GUARDED_REG:
            /* A frame register the loop leaves alone (an outer loop's variable
             * read by an inner loop): its value and type are the same on every
             * trip. Frame slots change through STORE_REG and item stores
             * (`regs`), other runtime writes (none: `runtime_dirty`) and calls
             * (exec may rebind a local: `heap_dirty`). */
            return !loop->heap_dirty && !loop->runtime_dirty && licm_receiver_stable(inst, loop);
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
/*
 * The loop of every back edge into `header` (a loop with two ways back, as
 * a range loop whose last trip writes its variable on the way to the exit
 * test, or a `continue`, is one loop: the natural loop of one edge alone would
 * see the other latch as a way in, and nothing could leave through it).
 * `latch` is one of them; the loop is handled once, at its first latch
 * (licm_first_latch).
 */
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
    c11__foreach(JitBlockId, &jit_region_block_const(region, header)->predecessors, p) {
        if(!flow->reachable[*p] || member[*p] || !opt_dominates(flow, header, *p)) continue;
        member[*p] = true;
        work[count++] = *p;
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

/* Is `latch` the first block that closes a loop at `header`? (Each loop once.) */
static bool licm_first_latch(const JitRegion* region, const JitOptFlow* flow, JitBlockId latch, JitBlockId header) {
    c11__foreach(JitBlockId, &jit_region_block_const(region, header)->predecessors, p)
        if(*p < latch && flow->reachable[*p] && opt_dominates(flow, header, *p)) return false;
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
            if(!opt_dominates(flow, header, (JitBlockId)latch) || flow->root[header] ||
               !licm_first_latch(region, flow, (JitBlockId)latch, header))
                continue;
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
 * The resume state for guards hoisted onto the way into a loop that ends in
 * `block`: the frame as the header at `header_pc` finds it there, which the
 * region's builder left as the block's last instruction (a SAFEPOINT tagged
 * JIT_IMM_ENTRY_STATE: the registers pending on that edge, the iterator the
 * loop has not made). INVALID when the edge has none (a guard then moves
 * only where the path from the region's entry can be re-run).
 *
 * The state is the builder's, not derived here: the header's own state (its
 * backedge poll's) names what an iteration leaves, and its values have no
 * entry-side equivalent in general (a register written as a number in the
 * loop that came in as raw words, a constant assigned inside).
 */
static JitStateId licm_entry_state(const JitRegion* region, JitBlockId block, int32_t header_pc) {
    const JitBlock* b = jit_region_block_const(region, block);
    if(header_pc < 0) return JIT_INVALID_STATE;
    for(int i = b->insts.length - 1; i >= 0; i--) {
        const JitInst* inst = jit_region_inst_const(region, c11__getitem(JitInstId, &b->insts, i));
        if(inst->removed || inst->op != JIT_OP_SAFEPOINT || inst->imm.u32 != JIT_IMM_ENTRY_STATE ||
           inst->resume_state == JIT_INVALID_STATE)
            continue;
        return c11__at(JitState, &region->states, inst->resume_state)->bytecode_ip == header_pc ? inst->resume_state
                                                                                               : JIT_INVALID_STATE;
    }
    return JIT_INVALID_STATE;
}

/*
 * ---------- Loops with several entries ----------
 *
 * A region with side entries (the interpreter enters a loop body at the inner
 * headers' pcs too) has loops no block of which dominates the rest, so the
 * natural-loop search above finds nothing to hoist from. Such a loop is a
 * strongly connected component with several entry edges. An invariant
 * instruction is then computed once on every entry edge (in the predecessor
 * when the edge is its only one, else in a block split from it) and the copies
 * meet inside through phis placed by a plain SSA construction (read a block's
 * value: the copy in an edge block, the predecessor's in a block with one,
 * else a phi); phis that turn out trivial are dropped again. Equal
 * expressions (the same list header read in several places) share one set of
 * copies and phis.
 *
 * A hoisted guard exits from an edge block either with the frame as the
 * region found it (the edge is reached from one entry without anything
 * written on the way: resume at that entry's pc) or through the state the
 * builder left on that edge (into an inner loop's header: licm_entry_state).
 *
 * An inner loop whose header is itself a side entry (the usual nested loop:
 * the interpreter enters at the pc of the hot inner header) sits inside such
 * a component, and what only it leaves alone (the outer loop's object, its
 * fields, a row) is invariant in it alone. It is a natural loop with several
 * predecessors outside: the same copies on its entry edges, and since every
 * edge enters the header, which dominates the loop, each value is a single
 * phi there, good for the resume states that name it as well.
 */
#define LICM_SCC_MAX_EDGES 8
#define LICM_SCC_MAX_KEYS 16
#define LICM_SCC_MAX_HOIST 64
#define LICM_SCC_MAX_PHIS 256

typedef struct LicmScc {
    bool member[JIT_OPT_MAX_BLOCKS];
    int edges;
    JitBlockId edge_pred[LICM_SCC_MAX_EDGES];  /* the block the copies go in: one successor */
    JitBlockId edge_entry[LICM_SCC_MAX_EDGES]; /* the member it enters */
    int32_t edge_pc[LICM_SCC_MAX_EDGES];       /* exit pc of guards copied there */
    JitStateId edge_state[LICM_SCC_MAX_EDGES]; /* their resume state (INVALID: frame as is) */
    bool edge_guard_ok[LICM_SCC_MAX_EDGES];
    /* A natural loop entered only at this block, which dominates the members
     * (INVALID for a general component): a hoisted value is then one phi here
     * for every use, states included. */
    JitBlockId header;
} LicmScc;

typedef struct LicmKey {
    JitTypeInfo type;
    JitValueId clone[LICM_SCC_MAX_EDGES]; /* the copy in each edge block */
    JitValueId memo[JIT_OPT_MAX_BLOCKS]; /* the value in each block, INVALID: not asked yet */
    JitInstId phis[LICM_SCC_MAX_PHIS];
    int phi_count;
    bool guarded;
} LicmKey;

/* Strongly connected components of the reachable blocks (Tarjan, iterative). */
static int licm_sccs(const JitRegion* region, const JitOptFlow* flow, int* comp) {
    int index[JIT_OPT_MAX_BLOCKS], low[JIT_OPT_MAX_BLOCKS];
    JitBlockId stack[JIT_OPT_MAX_BLOCKS];
    bool on_stack[JIT_OPT_MAX_BLOCKS];
    struct { JitBlockId block; int next; } call[JIT_OPT_MAX_BLOCKS];
    int sp = 0, counter = 0, comps = 0;
    for(int b = 0; b < region->blocks.length; b++) {
        index[b] = -1;
        comp[b] = -1;
        on_stack[b] = false;
    }
    for(int root = 0; root < region->blocks.length; root++) {
        if(!flow->reachable[root] || index[root] >= 0) continue;
        int csp = 0;
        call[csp].block = (JitBlockId)root;
        call[csp++].next = 0;
        index[root] = low[root] = counter++;
        stack[sp++] = (JitBlockId)root;
        on_stack[root] = true;
        while(csp > 0) {
            const JitBlockId b = call[csp - 1].block;
            const JitBlock* block = jit_region_block_const(region, b);
            if(call[csp - 1].next < block->successors.length) {
                const JitBlockId s = c11__getitem(JitBlockId, &block->successors, call[csp - 1].next++);
                if(!flow->reachable[s]) continue;
                if(index[s] < 0) {
                    index[s] = low[s] = counter++;
                    stack[sp++] = s;
                    on_stack[s] = true;
                    call[csp].block = s;
                    call[csp++].next = 0;
                } else if(on_stack[s] && index[s] < low[b]) {
                    low[b] = index[s];
                }
                continue;
            }
            if(low[b] == index[b]) {
                JitBlockId x;
                do {
                    x = stack[--sp];
                    on_stack[x] = false;
                    comp[x] = comps;
                } while(x != b);
                comps++;
            }
            csp--;
            if(csp > 0 && low[b] < low[call[csp - 1].block]) low[call[csp - 1].block] = low[b];
        }
    }
    return comps;
}

static int32_t licm_block_pc(const JitRegion* region, JitBlockId b) {
    if(b == region->entry_block) return region->entry_ip;
    const JitBlock* block = jit_region_block_const(region, b);
    c11__foreach(JitInstId, &block->insts, id) {
        const JitInst* inst = jit_region_inst_const(region, *id);
        if(!inst->removed) return inst->source.bytecode_ip;
    }
    return -1;
}

/*
 * The pc at which the interpreter resumes when a guard placed in `block`
 * fails with the frame as the region found it: the one region entry the block
 * is reached from, when nothing on any path to it (the block included) wrote
 * a frame register, a list item or the heap, called or allocated. -1 when
 * there is no such pc. Blocks the exit point can be reached from are what
 * matters, not just its dominators: a block inside an outer loop sees the
 * whole outer body before it on the second trip round.
 */
static int32_t licm_restart_pc(const JitRegion* region, const JitOptFlow* flow, JitBlockId block) {
    bool seen[JIT_OPT_MAX_BLOCKS] = {false};
    JitBlockId work[JIT_OPT_MAX_BLOCKS];
    int count = 0, roots = 0;
    int32_t pc = -1;
    LicmEffects effects;
    licm_effects_init(&effects);
    work[count++] = block;
    seen[block] = true;
    while(count > 0) {
        const JitBlockId b = work[--count];
        const JitBlock* blk = jit_region_block_const(region, b);
        licm_effects_add_block(&effects, region, blk);
        if(!effects.restartable || effects.item_stores || effects.regs[0] | effects.regs[1] | effects.regs[2] | effects.regs[3])
            return -1;
        if(flow->root[b]) {
            roots++;
            pc = licm_block_pc(region, b);
        }
        c11__foreach(JitBlockId, &blk->predecessors, p) {
            if(!flow->reachable[*p] || seen[*p]) continue;
            seen[*p] = true;
            work[count++] = *p;
        }
    }
    return roots == 1 ? pc : -1;
}

/* A new block on the edge pred -> target, taking over pred's phi operands in target. */
static JitBlockId licm_split_edge(JitRegion* region, JitBlockId pred, JitBlockId target) {
    if(region->blocks.length >= JIT_OPT_MAX_BLOCKS) return JIT_INVALID_BLOCK;
    const JitBlock* p = jit_region_block_const(region, pred);
    if(p->insts.length == 0) return JIT_INVALID_BLOCK;
    const JitInst* term = jit_region_inst_const(region, c11_vector__back(JitInstId, &p->insts));
    if(term->op != JIT_OP_JUMP && term->op != JIT_OP_BRANCH) return JIT_INVALID_BLOCK;
    const uint32_t frequency = p->frequency;
    const JitBlockId nb = jit_region_add_block(region, frequency, 0);
    JitBuilder builder;
    jit_builder_init(&builder, region, nb);
    const JitBlock* head = jit_region_block_const(region, target);
    if(head->insts.length > 0) {
        const JitInst* first = jit_region_inst_const(region, c11__getitem(JitInstId, &head->insts, 0));
        jit_builder_set_source(&builder, first->source.bytecode_ip, first->source.line);
    }
    jit_builder_jump(&builder, target);
    JitInst* t = jit_region_inst(region, c11_vector__back(JitInstId, &jit_region_block(region, pred)->insts));
    if(t->op == JIT_OP_JUMP) {
        if(t->aux == target) t->aux = nb;
    } else {
        if(t->imm.u32 == target) t->imm.u32 = nb;
        if(t->aux == target) t->aux = nb;
    }
    /* Predecessor lists follow block order (jit_region_rebuild_cfg): rebuild,
     * then put the target's phi operands in the new order, the new block
     * taking the predecessor's. */
    JitBlockId old_preds[JIT_OPT_MAX_BLOCKS];
    int old_count = 0;
    c11__foreach(JitBlockId, &jit_region_block(region, target)->predecessors, op) {
        if(old_count < JIT_OPT_MAX_BLOCKS) old_preds[old_count++] = *op;
    }
    jit_region_rebuild_cfg(region);
    JitBlock* h = jit_region_block(region, target);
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
    return nb;
}

/* Emit an instruction in `block` ahead of its terminator; the new id. */
static JitInstId licm_emit_before_terminator(JitRegion* region, JitBlockId block, JitOpcode op, JitTypeInfo type,
                                             const JitValueId* operands, uint32_t count, JitImmediate imm,
                                             uint32_t aux, JitSourceLocation source) {
    JitBlock* b = jit_region_block(region, block);
    const JitInstId term = c11_vector__back(JitInstId, &b->insts);
    b->insts.length--;
    JitBuilder builder;
    jit_builder_init(&builder, region, block);
    jit_builder_set_source(&builder, source.bytecode_ip, source.line);
    const JitInstId id = jit_builder_emit(&builder, op, type, operands, count, imm, aux);
    b = jit_region_block(region, block);
    jit_scratch_push(JitInstId, region->use_scratch ? &region->scratch : NULL, &b->insts, term);
    return id;
}

/* The key's value on entry to `b`: an SSA construction over the component. */
static JitValueId licm_ssa_read(JitRegion* region, const LicmScc* scc, LicmKey* key, JitBlockId b, bool* failed) {
    if(key->memo[b] != JIT_INVALID_VALUE) return key->memo[b];
    for(int e = 0; e < scc->edges; e++) {
        if(scc->edge_pred[e] == b) {
            key->memo[b] = key->clone[e];
            return key->clone[e];
        }
    }
    const JitBlock* block = jit_region_block_const(region, b);
    const int preds = block->predecessors.length;
    if(preds == 0 || !scc->member[b]) {
        *failed = true;
        return JIT_INVALID_VALUE;
    }
    if(preds == 1) {
        const JitValueId v = licm_ssa_read(region, scc, key, c11__getitem(JitBlockId, &block->predecessors, 0), failed);
        key->memo[b] = v;
        return v;
    }
    if(key->phi_count >= LICM_SCC_MAX_PHIS || preds > JIT_OPT_MAX_BLOCKS) {
        *failed = true;
        return JIT_INVALID_VALUE;
    }
    /* The phi first (its operands point back at it round the loop), filled in after. */
    JitValueId ops[JIT_OPT_MAX_BLOCKS];
    for(int k = 0; k < preds; k++) ops[k] = 0;
    JitBlock* blk = jit_region_block(region, b);
    const JitInstId term = c11_vector__back(JitInstId, &blk->insts);
    blk->insts.length--;
    JitBuilder builder;
    jit_builder_init(&builder, region, b);
    const JitInst* first = jit_region_inst_const(region, c11__getitem(JitInstId, &blk->insts, 0));
    jit_builder_set_source(&builder, first->source.bytecode_ip, first->source.line);
    JitImmediate none;
    memset(&none, 0, sizeof(none));
    const JitInstId phi = jit_builder_emit(&builder, JIT_OP_PHI, key->type, ops, (uint32_t)preds, none, 0);
    blk = jit_region_block(region, b);
    blk->insts.length--; /* the phi: it goes first */
    FrontendArena* arena = region->use_scratch ? &region->scratch : NULL;
    jit_scratch_insert(JitInstId, arena, &blk->insts, 0, phi);
    jit_scratch_push(JitInstId, arena, &blk->insts, term);
    const JitValueId result = jit_region_inst_const(region, phi)->result;
    key->memo[b] = result;
    key->phis[key->phi_count++] = phi;
    for(int k = 0; k < preds; k++) {
        const JitBlockId pk = c11__getitem(JitBlockId, &jit_region_block_const(region, b)->predecessors, k);
        const JitValueId v = licm_ssa_read(region, scc, key, pk, failed);
        const JitInst* p = jit_region_inst_const(region, phi);
        c11__at(JitValueId, &region->operands, p->operands.offset)[k] = v;
    }
    return result;
}

/* Drop the key's phis whose operands all agree (or are the phi itself); the
 * replacement of a value, following dropped phis. */
static JitValueId licm_ssa_resolve(const JitRegion* region, const JitValueId* repl, JitValueId v) {
    (void)region;
    for(int guard = 0; guard < 64 && v != JIT_INVALID_VALUE && repl[v] != JIT_INVALID_VALUE && repl[v] != v; guard++)
        v = repl[v];
    return v;
}

static void licm_ssa_simplify(JitRegion* region, LicmKey* key, JitValueId* repl) {
    bool changed;
    do {
        changed = false;
        for(int i = 0; i < key->phi_count; i++) {
            JitInst* phi = jit_region_inst(region, key->phis[i]);
            if(phi->removed) continue;
            JitValueId* ops = c11__at(JitValueId, &region->operands, phi->operands.offset);
            JitValueId unique = JIT_INVALID_VALUE;
            bool same = true;
            for(uint32_t k = 0; k < phi->operands.count; k++) {
                ops[k] = licm_ssa_resolve(region, repl, ops[k]);
                if(ops[k] == phi->result) continue;
                if(unique == JIT_INVALID_VALUE) unique = ops[k];
                else if(ops[k] != unique) same = false;
            }
            if(same && unique != JIT_INVALID_VALUE) {
                repl[phi->result] = unique;
                phi->removed = true;
                phi->op = JIT_OP_NOP;
                phi->operands.count = 0;
                changed = true;
            }
        }
    } while(changed);
}

static bool licm_value_in_state(const JitRegion* region, JitValueId v) {
    c11__foreach(JitValueId, &region->state_values, sv) {
        if(*sv == v) return true;
    }
    return false;
}

/* Hoist out of one multi-entry component; true when the region changed. */
static bool licm_scc_hoist(JitRegion* region, JitOptFlow* flow, JitBlockId* owner, LicmScc* scc) {
    LicmEffects loop;
    licm_effects_init(&loop);
    for(int b = 0; b < region->blocks.length; b++)
        if(scc->member[b]) licm_effects_add_block(&loop, region, jit_region_block_const(region, (JitBlockId)b));

    /* The hoistable set: candidates whose operands are hoisted too or defined
     * outside, above every edge; results used inside only and by no state. */
    JitInstId hoist[LICM_SCC_MAX_HOIST];
    int hoist_count = 0;
    bool in_set[JIT_OPT_MAX_LICM_INSTS];
    bool rejected[JIT_OPT_MAX_LICM_INSTS];
    const int inst_count = region->insts.length; /* the copies and phis made below come after */
    memset(in_set, 0, sizeof(bool) * (size_t)inst_count);
    memset(rejected, 0, sizeof(bool) * (size_t)inst_count);
    bool progress;
    do {
        progress = false;
        for(int b = 0; b < region->blocks.length && hoist_count < LICM_SCC_MAX_HOIST; b++) {
            if(!scc->member[b]) continue;
            const JitBlock* block = jit_region_block_const(region, (JitBlockId)b);
            c11__foreach(JitInstId, &block->insts, idp) {
                const JitInstId id = *idp;
                if(in_set[id] || rejected[id] || hoist_count >= LICM_SCC_MAX_HOIST) continue;
                const JitInst* inst = jit_region_inst_const(region, id);
                const bool guarded = licm_guarded_candidate(inst, &loop);
                const bool read = licm_read_candidate(inst, &loop);
                if(!guarded && !read && (!licm_safe(inst) || inst->op == JIT_OP_CONST_I64 || inst->op == JIT_OP_CONST_BOOL)) {
                    rejected[id] = true;
                    continue;
                }
                if(guarded) {
                    bool ok = true;
                    for(int e = 0; e < scc->edges; e++) ok &= scc->edge_guard_ok[e];
                    if(!ok) { rejected[id] = true; continue; }
                }
                const JitValueId* operands = jit_inst_operands(region, inst);
                bool ok = true, pending = false;
                for(uint32_t n = 0; n < inst->operands.count && ok; n++) {
                    const JitInstId def = jit_region_value_const(region, operands[n])->def;
                    if(def >= (JitInstId)region->insts.length || owner[def] == JIT_INVALID_BLOCK ||
                       jit_region_inst_const(region, def)->removed) {
                        ok = false;
                    } else if(scc->member[owner[def]]) {
                        if(in_set[def]) continue;
                        if(rejected[def]) ok = false; else pending = true;
                    } else {
                        for(int e = 0; e < scc->edges && ok; e++)
                            if(!opt_dominates(flow, owner[def], scc->edge_pred[e])) ok = false;
                    }
                }
                if(!ok) { rejected[id] = true; continue; }
                if(pending) continue;
                /* Uses: inside the component only, in instructions, not in states
                 * (a loop entered at its header: anywhere, its phi dominates them). */
                if(scc->header == JIT_INVALID_BLOCK && licm_value_in_state(region, inst->result)) {
                    rejected[id] = true;
                    continue;
                }
                for(int ub = 0; ub < region->blocks.length && ok && scc->header == JIT_INVALID_BLOCK; ub++) {
                    if(scc->member[ub]) continue;
                    const JitBlock* u = jit_region_block_const(region, (JitBlockId)ub);
                    c11__foreach(JitInstId, &u->insts, uid) {
                        const JitInst* use = jit_region_inst_const(region, *uid);
                        if(use->removed) continue;
                        const JitValueId* uops = jit_inst_operands(region, use);
                        for(uint32_t n = 0; n < use->operands.count; n++)
                            if(uops[n] == inst->result) ok = false;
                    }
                }
                if(!ok) { rejected[id] = true; continue; }
                in_set[id] = true;
                hoist[hoist_count++] = id;
                progress = true;
            }
        }
    } while(progress);
    if(hoist_count == 0) return false;

    static LicmKey keys[LICM_SCC_MAX_KEYS]; /* 16 x ~2 KB: too big for the stack, one pass at a time */
    int key_of[LICM_SCC_MAX_HOIST];
    int key_count = 0;
    JitValueId* repl = (JitValueId*)malloc(sizeof(JitValueId) * (size_t)(region->values.length + hoist_count * (LICM_SCC_MAX_EDGES + LICM_SCC_MAX_PHIS) + 16));
    if(repl == NULL) return false;
    const int repl_capacity = region->values.length + hoist_count * (LICM_SCC_MAX_EDGES + LICM_SCC_MAX_PHIS) + 16;
    for(int i = 0; i < repl_capacity; i++) repl[i] = JIT_INVALID_VALUE;
    bool changed = false;
    for(int h = 0; h < hoist_count; h++) {
        const JitInstId id = hoist[h];
        const JitInst* inst = jit_region_inst_const(region, id);
        const JitValueId* operands = jit_inst_operands(region, inst);
        /* The operands of a copy on the first edge: hoisted ones by their copies. */
        JitValueId mapped0[16];
        if(inst->operands.count > 16) break;
        for(uint32_t n = 0; n < inst->operands.count; n++) {
            mapped0[n] = operands[n];
            const JitInstId def = jit_region_value_const(region, operands[n])->def;
            for(int j = 0; j < h; j++)
                if(hoist[j] == def) mapped0[n] = keys[key_of[j]].clone[0];
        }
        /* An earlier hoisted instruction computing the same thing? */
        int k = -1;
        for(int c = 0; c < key_count && k < 0; c++) {
            const JitInst* rep = jit_region_inst_const(region, jit_region_value_const(region, keys[c].clone[0])->def);
            if(rep->op != inst->op || rep->aux != inst->aux || rep->operands.count != inst->operands.count ||
               memcmp(&rep->imm, &inst->imm, sizeof(rep->imm)) != 0 || !jit_type_equal(rep->type, inst->type) ||
               rep->effects != inst->effects)
                continue;
            const JitValueId* rops = jit_inst_operands(region, rep);
            bool same = true;
            for(uint32_t n = 0; n < inst->operands.count && same; n++) same = rops[n] == mapped0[n];
            if(same) k = c;
        }
        if(k < 0) {
            if(key_count >= LICM_SCC_MAX_KEYS) break;
            k = key_count++;
            LicmKey* key = &keys[k];
            key->type = inst->type;
            key->phi_count = 0;
            key->guarded = licm_guarded_candidate(inst, &loop);
            for(int b = 0; b < JIT_OPT_MAX_BLOCKS; b++) key->memo[b] = JIT_INVALID_VALUE;
            for(int e = 0; e < scc->edges; e++) {
                JitValueId mapped[16];
                for(uint32_t n = 0; n < inst->operands.count; n++) {
                    mapped[n] = operands[n];
                    const JitInstId def = jit_region_value_const(region, operands[n])->def;
                    for(int j = 0; j < h; j++)
                        if(hoist[j] == def) mapped[n] = keys[key_of[j]].clone[e];
                }
                const JitInstId copy = licm_emit_before_terminator(region, scc->edge_pred[e], inst->op, inst->type,
                                                                   mapped, inst->operands.count, inst->imm, inst->aux,
                                                                   inst->source);
                inst = jit_region_inst_const(region, id); /* the vector may have moved */
                operands = jit_inst_operands(region, inst);
                JitInst* ci = jit_region_inst(region, copy);
                ci->effects = inst->effects;
                if(key->guarded) {
                    ci->resume_state = scc->edge_state[e];
                    ci->source.bytecode_ip = scc->edge_pc[e];
                }
                key->clone[e] = ci->result;
            }
        } else {
        }
        key_of[h] = k;
        LicmKey* key = &keys[k];
        /* Rewrite the uses inside: non-phi uses read their block's value, a phi's
         * operand the matching predecessor's. */
        bool failed = false;
        if(scc->header != JIT_INVALID_BLOCK) {
            /* One value for all: the header's phi over the copies. Every use but
             * those of instructions still to be hoisted (their copies take the
             * edge's), and the states. */
            const JitValueId old = inst->result;
            const JitValueId v = licm_ssa_read(region, scc, key, scc->header, &failed);
            if(!failed) {
                c11__foreach(JitInst, &region->insts, use) {
                    const JitInstId uid = (JitInstId)(use - (JitInst*)region->insts.data);
                    if(use->removed || uid == id || ((int)uid < inst_count && in_set[uid])) continue;
                    JitValueId* uops = c11__at(JitValueId, &region->operands, use->operands.offset);
                    for(uint32_t n = 0; n < use->operands.count; n++)
                        if(uops[n] == old) uops[n] = v;
                }
                c11__foreach(JitValueId, &region->state_values, sv) {
                    if(*sv == old) *sv = v;
                }
            }
        }
        for(int b = 0; b < region->blocks.length && !failed && scc->header == JIT_INVALID_BLOCK; b++) {
            if(!scc->member[b]) continue;
            const JitBlock* block = jit_region_block_const(region, (JitBlockId)b);
            for(int i = 0; i < block->insts.length && !failed; i++) {
                const JitInstId uid = c11__getitem(JitInstId, &block->insts, i);
                const JitInst* use = jit_region_inst_const(region, uid);
                if(use->removed || in_set[uid]) continue;
                for(uint32_t n = 0; n < use->operands.count && !failed; n++) {
                    if(jit_inst_operands(region, use)[n] != inst->result) continue;
                    JitBlockId at = (JitBlockId)b;
                    if(use->op == JIT_OP_PHI) at = c11__getitem(JitBlockId, &block->predecessors, (int)n);
                    const JitValueId v = licm_ssa_read(region, scc, key, at, &failed);
                    if(failed) break;
                    use = jit_region_inst_const(region, uid);
                    c11__at(JitValueId, &region->operands, use->operands.offset)[n] = v;
                    block = jit_region_block_const(region, (JitBlockId)b);
                }
            }
        }
        if(failed) {
            /* Leave things consistent: the original stays, the copies are dead code. */
            changed = true;
            break;
        }
        JitInst* dead = jit_region_inst(region, id);
        dead->removed = true;
        dead->op = JIT_OP_NOP;
        dead->operands.count = 0;
        dead->effects = JIT_EFFECT_NONE;
        dead->resume_state = JIT_INVALID_STATE;
        changed = true;
    }
    /* Trivial phis go; everything that named them follows the replacement. */
    bool any_phi = false;
    for(int c = 0; c < key_count; c++) {
        if(region->values.length > repl_capacity) break;
        licm_ssa_simplify(region, &keys[c], repl);
        any_phi |= keys[c].phi_count > 0;
    }
    if(any_phi && region->values.length <= repl_capacity) {
        c11__foreach(JitInst, &region->insts, use) {
            if(use->removed) continue;
            JitValueId* ops = c11__at(JitValueId, &region->operands, use->operands.offset);
            for(uint32_t n = 0; n < use->operands.count; n++) ops[n] = licm_ssa_resolve(region, repl, ops[n]);
        }
        if(scc->header != JIT_INVALID_BLOCK) {
            c11__foreach(JitValueId, &region->state_values, sv) {
                if(*sv != JIT_INVALID_VALUE && *sv < (JitValueId)repl_capacity) *sv = licm_ssa_resolve(region, repl, *sv);
            }
        }
    }
    free(repl);
    return changed;
}

/*
 * Hoist out of the component `scc` (its members set, `header` for a natural
 * loop): find its entry edges, prepare a block on each, say how a guard
 * copied there leaves, hoist. False in *alive when the flow could not be
 * recomputed (the pass stops).
 */
static bool licm_component(JitRegion* region, JitOptFlow* flow, LicmScc* scc, bool* alive) {
    bool changed = false;
    /* Entry edges. */
    bool too_many = false;
    scc->edges = 0;
    for(int b = 0; b < region->blocks.length && !too_many; b++) {
        if(!scc->member[b]) continue;
        const JitBlock* block = jit_region_block_const(region, (JitBlockId)b);
        c11__foreach(JitBlockId, &block->predecessors, p) {
            if(!flow->reachable[*p] || scc->member[*p]) continue;
            if(scc->edges >= LICM_SCC_MAX_EDGES) { too_many = true; break; }
            scc->edge_pred[scc->edges] = *p;
            scc->edge_entry[scc->edges++] = (JitBlockId)b;
        }
    }
    if(too_many || scc->edges < 2) return false; /* one entry: a natural loop, handled above */
    if(scc->header != JIT_INVALID_BLOCK) {
        for(int e = 0; e < scc->edges; e++)
            if(scc->edge_entry[e] != scc->header) return false;
    }
    /* Anything to hoist at all (operands outside, roughly)? Else no edge is split. */
    LicmEffects loop;
    licm_effects_init(&loop);
    for(int b = 0; b < region->blocks.length; b++)
        if(scc->member[b]) licm_effects_add_block(&loop, region, jit_region_block_const(region, (JitBlockId)b));
    bool any = false;
    for(int b = 0; b < region->blocks.length && !any; b++) {
        if(!scc->member[b]) continue;
        const JitBlock* block = jit_region_block_const(region, (JitBlockId)b);
        c11__foreach(JitInstId, &block->insts, id) {
            const JitInst* inst = jit_region_inst_const(region, *id);
            if(licm_guarded_candidate(inst, &loop) || licm_read_candidate(inst, &loop)) { any = true; break; }
        }
    }
    if(!any) return false;
    /* Edge blocks: the predecessor when the edge is its only successor, else a split. */
    bool split = false;
    for(int e = 0; e < scc->edges; e++) {
        if(jit_region_block_const(region, scc->edge_pred[e])->successors.length == 1) continue;
        const JitBlockId nb = licm_split_edge(region, scc->edge_pred[e], scc->edge_entry[e]);
        if(nb == JIT_INVALID_BLOCK) { split = false; scc->edges = 0; break; }
        scc->edge_pred[e] = nb;
        split = true;
        changed = true;
    }
    if(scc->edges == 0) return changed;
    if(split && !opt_flow_init(region, flow)) { *alive = false; return changed; }
    JitBlockId owner[JIT_OPT_MAX_LICM_INSTS];
    if(region->insts.length > JIT_OPT_MAX_LICM_INSTS) { *alive = false; return changed; }
    for(int i = 0; i < region->insts.length; i++) owner[i] = JIT_INVALID_BLOCK;
    c11__foreach(JitBlock, &region->blocks, block) {
        c11__foreach(JitInstId, &block->insts, id) owner[*id] = block->id;
    }
    /* How a guard copied onto each edge leaves. */
    for(int e = 0; e < scc->edges; e++) {
        scc->edge_state[e] = JIT_INVALID_STATE;
        scc->edge_pc[e] = licm_restart_pc(region, flow, scc->edge_pred[e]);
        scc->edge_guard_ok[e] = scc->edge_pc[e] >= 0;
        if(!scc->edge_guard_ok[e]) {
            const int32_t pc = licm_block_pc(region, scc->edge_entry[e]);
            const JitStateId st = licm_entry_state(region, scc->edge_pred[e], pc);
            if(st != JIT_INVALID_STATE) {
                scc->edge_state[e] = st;
                scc->edge_pc[e] = pc;
                scc->edge_guard_ok[e] = true;
            }
        }
    }
    if(licm_scc_hoist(region, flow, owner, scc)) {
        changed = true;
        jit_region_recompute_uses(region);
        /* Owners and flow are stale for the next component: recompute. */
        if(!opt_flow_init(region, flow)) *alive = false;
    } else if(split) {
        jit_region_recompute_uses(region);
    }
    return changed;
}

/* Multi-entry loops of the region: the inner loops entered at their header
 * from several blocks first (what they hoist may leave the whole component
 * next), then the components. */
static bool licm_multi_entry(JitRegion* region) {
    JitOptFlow flow;
    if(!opt_flow_init(region, &flow)) return false;
    bool changed = false, alive = true;
    static LicmScc scc;
    for(int latch = 0; latch < region->blocks.length && alive; latch++) {
        if(!flow.reachable[latch]) continue;
        for(int si = 0; si < jit_region_block_const(region, (JitBlockId)latch)->successors.length && alive; si++) {
            const JitBlockId header =
                c11__getitem(JitBlockId, &jit_region_block_const(region, (JitBlockId)latch)->successors, si);
            if(!opt_dominates(&flow, header, (JitBlockId)latch) || flow.root[header] ||
               !licm_first_latch(region, &flow, (JitBlockId)latch, header))
                continue;
            memset(&scc, 0, sizeof(scc));
            if(!licm_loop_members(region, &flow, (JitBlockId)latch, header, scc.member)) continue;
            if(licm_outside_pred(region, scc.member, header) != JIT_INVALID_BLOCK) continue; /* one preheader: done */
            scc.header = header;
            changed |= licm_component(region, &flow, &scc, &alive);
        }
    }
    if(!alive) return changed;
    int comp[JIT_OPT_MAX_BLOCKS];
    const int comps = licm_sccs(region, &flow, comp);
    for(int c = 0; c < comps && alive; c++) {
        memset(&scc, 0, sizeof(scc));
        scc.header = JIT_INVALID_BLOCK;
        int size = 0;
        bool cyclic = false;
        for(int b = 0; b < region->blocks.length; b++) {
            if(comp[b] != c) continue;
            scc.member[b] = true;
            size++;
            const JitBlock* block = jit_region_block_const(region, (JitBlockId)b);
            c11__foreach(JitBlockId, &block->successors, s) cyclic |= *s == (JitBlockId)b;
        }
        if(size < 2 && !cyclic) continue;
        changed |= licm_component(region, &flow, &scc, &alive);
    }
    return changed;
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
            if(!opt_dominates(&flow, header, (JitBlockId)latch) || flow.root[header] ||
               !licm_first_latch(region, &flow, (JitBlockId)latch, header))
                continue;
            bool member[JIT_OPT_MAX_BLOCKS];
            if(!licm_loop_members(region, &flow, (JitBlockId)latch, header, member)) continue;
            const JitBlockId preheader = licm_outside_pred(region, member, header);
            if(preheader == JIT_INVALID_BLOCK) continue;
            JitBlock* pre = jit_region_block(region, preheader);
            if(pre->successors.length != 1 || pre->insts.length == 0) continue;
            /* Guards may move when an exit from the preheader can be expressed:
             * the path from the entry can be re-run (entry_clean: restart at the
             * entry pc), else through the edge's own state (licm_entry_state). */
            LicmEffects loop_effects;
            licm_effects_init(&loop_effects);
            for(int b = 0; b < region->blocks.length; b++)
                if(member[b]) licm_effects_add_block(&loop_effects, region, jit_region_block_const(region, (JitBlockId)b));
            const int32_t restart_pc = licm_restart_pc(region, &flow, preheader);
            const bool entry_clean = restart_pc >= 0;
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
                                hoist_pc = licm_block_pc(region, header);
                                hoist_state = licm_entry_state(region, preheader, hoist_pc);
                            }
                            if(hoist_state == JIT_INVALID_STATE) continue;
                        }
                        if(guarded) {
                            JitInst* moved = jit_region_inst(region, id);
                            moved->resume_state = entry_clean ? JIT_INVALID_STATE : hoist_state;
                            moved->source.bytecode_ip = entry_clean ? restart_pc : hoist_pc;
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
    changed |= licm_multi_entry(region);
    return changed;
}

/*
 * ---------- A range loop's item indexes, checked on the way in ----------
 *
 * x[j + c] in a loop over a range (c a constant, or an int the loop does
 * not change, added or subtracted, as the step, the data and the length
 * below): the header leaves when the count phi is
 * zero and every way back takes it one lower, j's phi goes up by the same
 * step on every way back (the range's advance), and the list's data and
 * length are the same round the loop (defined outside it, or phis of the
 * header that only pass themselves round: LICM read them on the way in,
 * which it does only when the loop cannot change them). Every index the
 * loop forms then lies between the first (j0 + c) and the last
 * (j0 + (count0 - 1) * step0 + c), so one check of both on each edge into
 * the loop (ITEM_BOUNDS) does what the check of every trip did, and the
 * ITEM_ADDR keeps only its address (JIT_IMM_ITEM_INDEX_PROVEN). An empty
 * range passes (no trip indexes anything); a negative index (one from the
 * end) fails the entry check as one past the end does.
 *
 * A failed entry check leaves as LICM's hoisted guards do: the interpreter
 * takes the loop from its header with the frame of the way in, and raises
 * the IndexError on the trip that makes it, with that trip's state. The code
 * is then compiled again without these checks (region->loop_bounds_off),
 * which is today's check on every trip.
 */
#define LOOP_BOUNDS_EDGES 8
#define LOOP_BOUNDS_KEYS 8
#define LOOP_BOUNDS_ADDRS 16

typedef struct LoopBoundsKey {
    JitValueId index_phi;
    JitValueId step;
    JitValueId length;
    int64_t offset;
    JitValueId added;  /* an int the loop does not change, added to j (or JIT_INVALID_VALUE) */
    uint32_t sign;     /* 1: added, 2: subtracted */
} LoopBoundsKey;

/* v on entry edge k (predecessor index k of `header`): the operand of a
 * header phi that only passes itself round, v itself when the loop does not
 * define it; JIT_INVALID_VALUE when it changes round the loop. */
static JitValueId bounds_entry_value(const JitRegion* region, const JitBlock* header, const bool* member,
                                     const JitBlockId* owner, JitValueId v, int k) {
    const JitInst* def = defining_inst(region, v);
    if(def == NULL) return JIT_INVALID_VALUE;
    const JitBlockId at = owner[jit_region_value_const(region, v)->def];
    if(at == JIT_INVALID_BLOCK) return JIT_INVALID_VALUE;
    if(!member[at]) return v;
    if(at != header->id || def->op != JIT_OP_PHI || def->operands.count != (uint32_t)header->predecessors.length)
        return JIT_INVALID_VALUE;
    const JitValueId* ops = jit_inst_operands(region, def);
    for(int i = 0; i < header->predecessors.length; i++)
        if(member[c11__getitem(JitBlockId, &header->predecessors, i)] && ops[i] != v) return JIT_INVALID_VALUE;
    return ops[k];
}

/* The one value phi `phi` of `header` takes on every way back, or JIT_INVALID_VALUE. */
static JitValueId bounds_back_value(const JitRegion* region, const JitBlock* header, const bool* member,
                                    const JitInst* phi) {
    if(phi->operands.count != (uint32_t)header->predecessors.length) return JIT_INVALID_VALUE;
    const JitValueId* ops = jit_inst_operands(region, phi);
    JitValueId back = JIT_INVALID_VALUE;
    for(int i = 0; i < header->predecessors.length; i++) {
        if(!member[c11__getitem(JitBlockId, &header->predecessors, i)]) continue;
        if(back != JIT_INVALID_VALUE && ops[i] != back) return JIT_INVALID_VALUE;
        back = ops[i];
    }
    return back;
}

bool jit_opt_loop_bounds(JitRegion* region) {
    if(region->loop_bounds_off || region->blocks.length <= 1 || region->insts.length > JIT_OPT_MAX_LICM_INSTS)
        return false;
    bool any = false;
    c11__foreach(JitInst, &region->insts, inst) {
        if(!inst->removed && inst->op == JIT_OP_ITEM_ADDR && inst->operands.count == 3 &&
           (inst->imm.u32 & JIT_IMM_ITEM_INDEX_PROVEN) == 0) {
            any = true;
            break;
        }
    }
    if(!any) return false;
    JitOptFlow flow;
    if(!opt_flow_init(region, &flow)) return false;
    JitBlockId owner[JIT_OPT_MAX_LICM_INSTS];
    for(int i = 0; i < region->insts.length; i++) owner[i] = JIT_INVALID_BLOCK;
    c11__foreach(JitBlock, &region->blocks, block) {
        c11__foreach(JitInstId, &block->insts, id) owner[*id] = block->id;
    }
    bool changed = false;
    const int nblocks = region->blocks.length;
    /* How often blocks run (ranges_block_runs): a side entry has its loop's frequency. */
    int8_t cyclic[JIT_OPT_MAX_BLOCKS];
    memset(cyclic, -1, sizeof(cyclic));
    for(int hb = 0; hb < nblocks; hb++) {
        if(!flow.reachable[hb] || flow.root[hb]) continue;
        const JitBlock* header = jit_region_block_const(region, (JitBlockId)hb);
        if(header->insts.length < 2 || header->predecessors.length > JIT_OPT_MAX_BLOCKS) continue;
        /* The range header's test: count != 0 ? body : exit. */
        const JitInst* term = jit_region_inst_const(region, c11_vector__back(JitInstId, &header->insts));
        if(term->removed || term->op != JIT_OP_BRANCH || term->operands.count != 1) continue;
        const JitInst* test = defining_inst(region, jit_inst_operands(region, term)[0]);
        int64_t k;
        if(test == NULL || test->op != JIT_OP_NE_I64 || test->operands.count != 2 ||
           !const_i64(region, jit_inst_operands(region, test)[1], &k) || k != 0)
            continue;
        const JitValueId count = jit_inst_operands(region, test)[0];
        const JitInst* count_phi = defining_inst(region, count);
        const JitInstId count_def = jit_region_value_const(region, count)->def;
        if(count_phi == NULL || count_phi->op != JIT_OP_PHI || owner[count_def] != (JitBlockId)hb) continue;
        JitBlockId latch = JIT_INVALID_BLOCK;
        c11__foreach(JitBlockId, &header->predecessors, p) {
            if(flow.reachable[*p] && opt_dominates(&flow, (JitBlockId)hb, *p)) {
                latch = *p;
                break;
            }
        }
        bool member[JIT_OPT_MAX_BLOCKS];
        if(latch == JIT_INVALID_BLOCK || !licm_loop_members(region, &flow, latch, (JitBlockId)hb, member)) continue;
        const JitBlockId body = term->imm.u32, out = term->aux;
        if(body >= (JitBlockId)nblocks || out >= (JitBlockId)nblocks || !member[body] || member[out]) continue;
        /* Every way back takes the count one lower. */
        const JitInst* fewer = defining_inst(region, bounds_back_value(region, header, member, count_phi));
        if(fewer == NULL || fewer->op != JIT_OP_SUB_I64 || fewer->operands.count != 2 ||
           jit_inst_operands(region, fewer)[0] != count || !const_i64(region, jit_inst_operands(region, fewer)[1], &k) ||
           k != 1)
            continue;
        /* Nothing in the loop that could change a list's length (a call, an append). */
        LicmEffects effects;
        licm_effects_init(&effects);
        for(int b = 0; b < nblocks; b++)
            if(member[b]) licm_effects_add_block(&effects, region, jit_region_block_const(region, (JitBlockId)b));
        if(effects.heap_dirty) continue;
        /* The edges in, and how a check on each leaves (as LICM's hoisted guards). */
        int edge_index[LOOP_BOUNDS_EDGES];
        JitBlockId edge_pred[LOOP_BOUNDS_EDGES];
        JitStateId edge_state[LOOP_BOUNDS_EDGES];
        int32_t edge_pc[LOOP_BOUNDS_EDGES];
        int edges = 0;
        bool ok = true;
        uint64_t entry_runs = 0;
        const int32_t header_pc = licm_block_pc(region, (JitBlockId)hb);
        for(int i = 0; i < header->predecessors.length && ok; i++) {
            const JitBlockId p = c11__getitem(JitBlockId, &header->predecessors, i);
            if(member[p]) continue;
            const JitBlock* pred = jit_region_block_const(region, p);
            if(edges == LOOP_BOUNDS_EDGES || !flow.reachable[p] || pred->successors.length != 1 || pred->insts.length == 0) {
                ok = false;
                break;
            }
            int32_t pc = licm_restart_pc(region, &flow, p);
            JitStateId state = JIT_INVALID_STATE;
            if(pc < 0) {
                pc = header_pc;
                state = licm_entry_state(region, p, header_pc);
                if(state == JIT_INVALID_STATE) ok = false;
            }
            edge_index[edges] = i;
            edge_pred[edges] = p;
            edge_state[edges] = state;
            edge_pc[edges] = pc;
            edges++;
            entry_runs += ranges_block_runs(region, p, cyclic);
        }
        if(!ok || edges == 0) continue;
        /* The item accesses through j + c, hotter than the way in. */
        LoopBoundsKey keys[LOOP_BOUNDS_KEYS];
        JitInstId addrs[LOOP_BOUNDS_ADDRS];
        int nkeys = 0, naddrs = 0;
        for(int b = 0; b < nblocks; b++) {
            if(!member[b] || b == hb || !opt_dominates(&flow, body, (JitBlockId)b)) continue;
            const JitBlock* block = jit_region_block_const(region, (JitBlockId)b);
            if(ranges_block_runs(region, (JitBlockId)b, cyclic) <= entry_runs) continue;
            c11__foreach(JitInstId, &block->insts, id) {
                const JitInst* inst = jit_region_inst_const(region, *id);
                if(inst->removed || inst->op != JIT_OP_ITEM_ADDR || inst->operands.count != 3 ||
                   (inst->imm.u32 & JIT_IMM_ITEM_INDEX_PROVEN) != 0 || naddrs == LOOP_BOUNDS_ADDRS)
                    continue;
                const JitValueId* io = jit_inst_operands(region, inst);
                JitValueId j = io[0], added = JIT_INVALID_VALUE;
                int64_t offset = 0;
                uint32_t sign = 0;
                const JitInst* sum = defining_inst(region, io[0]);
                if(sum != NULL && (sum->op == JIT_OP_ADD_I64 || sum->op == JIT_OP_SUB_I64) && sum->operands.count == 2) {
                    /* j + c, c + j, j - c: c a constant or an int the loop does not change. */
                    const JitValueId* so = jit_inst_operands(region, sum);
                    const bool add = sum->op == JIT_OP_ADD_I64;
                    for(int side = 0; side < (add ? 2 : 1) && j == io[0]; side++) {
                        const JitValueId other = so[side == 0 ? 1 : 0];
                        const JitInst* other_def = defining_inst(region, other);
                        if(const_i64(region, other, &k)) {
                            j = so[side];
                            offset = add ? k : -k;
                        } else if(other_def != NULL && other_def->type.representation == JIT_TYPE_I64 &&
                                  bounds_entry_value(region, header, member, owner, other, edge_index[0]) !=
                                      JIT_INVALID_VALUE) {
                            j = so[side];
                            added = other;
                            sign = add ? 1u : 2u;
                        }
                    }
                }
                if(offset < -(INT64_C(1) << 30) || offset > (INT64_C(1) << 30)) continue;
                /* j: a phi of the header that the range's advance moves on. */
                const JitInst* j_phi = defining_inst(region, j);
                if(j_phi == NULL || j_phi->op != JIT_OP_PHI ||
                   owner[jit_region_value_const(region, j)->def] != (JitBlockId)hb)
                    continue;
                const JitInst* advance = defining_inst(region, bounds_back_value(region, header, member, j_phi));
                if(advance == NULL || advance->op != JIT_OP_ADD_I64 || advance->operands.count != 2 ||
                   jit_inst_operands(region, advance)[0] != j ||
                   !(advance->imm.u32 == JIT_IMM_INT_RANGE_STEP ||
                     (advance->imm.u32 == JIT_IMM_INT_WRAPS && advance->aux == JIT_AUX_RANGE_ADVANCE)))
                    continue;
                const JitValueId step = jit_inst_operands(region, advance)[1];
                /* The step, the items and the length the same round the loop;
                 * the length that of those items. */
                bool fits = true;
                for(int e = 0; e < edges && fits; e++) {
                    const JitValueId s = bounds_entry_value(region, header, member, owner, step, edge_index[e]);
                    const JitValueId d = bounds_entry_value(region, header, member, owner, io[1], edge_index[e]);
                    const JitValueId n = bounds_entry_value(region, header, member, owner, io[2], edge_index[e]);
                    const JitInst* length = defining_inst(region, n);
                    fits = s != JIT_INVALID_VALUE && d != JIT_INVALID_VALUE && length != NULL &&
                           (added == JIT_INVALID_VALUE ||
                            bounds_entry_value(region, header, member, owner, added, edge_index[e]) != JIT_INVALID_VALUE) &&
                           length->op == JIT_OP_ITEM_LENGTH && length->operands.count >= 1 &&
                           jit_inst_operands(region, length)[0] == d;
                }
                if(!fits) continue;
                int key = -1;
                for(int q = 0; q < nkeys; q++)
                    if(keys[q].index_phi == j && keys[q].step == step && keys[q].length == io[2] &&
                       keys[q].offset == offset && keys[q].added == added && keys[q].sign == sign)
                        key = q;
                if(key < 0) {
                    if(nkeys == LOOP_BOUNDS_KEYS) continue;
                    keys[nkeys++] = (LoopBoundsKey){j, step, io[2], offset, added, sign};
                }
                addrs[naddrs++] = *id;
            }
        }
        if(naddrs == 0) continue;
        /* The checks on every edge in, before its jump to the header. */
        for(int e = 0; e < edges; e++) {
            const JitBlock* pred = jit_region_block_const(region, edge_pred[e]);
            const JitSourceLocation source =
                jit_region_inst_const(region, c11_vector__back(JitInstId, &pred->insts))->source;
            for(int q = 0; q < nkeys; q++) {
                const int i = edge_index[e];
                const JitValueId operands[5] = {
                    jit_inst_operands(region, defining_inst(region, keys[q].index_phi))[i],
                    bounds_entry_value(region, header, member, owner, keys[q].step, i),
                    jit_inst_operands(region, jit_region_inst_const(region, count_def))[i],
                    bounds_entry_value(region, header, member, owner, keys[q].length, i),
                    keys[q].sign != 0 ? bounds_entry_value(region, header, member, owner, keys[q].added, i)
                                      : JIT_INVALID_VALUE,
                };
                JitImmediate imm = {.i64 = keys[q].offset};
                /* A step of 1 or -1 on this edge: the cheaper check. */
                int64_t unit = 0;
                const uint32_t form = const_i64(region, operands[1], &unit) && (unit == 1 || unit == -1)
                                          ? (unit == 1 ? JIT_ITEM_BOUNDS_UP : JIT_ITEM_BOUNDS_DOWN)
                                          : 0u;
                const JitInstId check = licm_emit_before_terminator(region, edge_pred[e], JIT_OP_ITEM_BOUNDS,
                                                                    jit_type_unknown(JIT_TYPE_VOID), operands,
                                                                    keys[q].sign != 0 ? 5u : 4u, imm,
                                                                    keys[q].sign | form, source);
                JitInst* placed = jit_region_inst(region, check);
                placed->resume_state = edge_state[e];
                placed->source.bytecode_ip = edge_pc[e];
                header = jit_region_block_const(region, (JitBlockId)hb);
            }
        }
        for(int a = 0; a < naddrs; a++) jit_region_inst(region, addrs[a])->imm.u32 |= JIT_IMM_ITEM_INDEX_PROVEN;
        changed = true;
        /* The instructions grew: the owners of the new ones (outside every loop here). */
        if(region->insts.length > JIT_OPT_MAX_LICM_INSTS) break;
        for(int i = 0; i < region->insts.length; i++) owner[i] = JIT_INVALID_BLOCK;
        c11__foreach(JitBlock, &region->blocks, block) {
            c11__foreach(JitInstId, &block->insts, id) owner[*id] = block->id;
        }
    }
    if(changed) jit_region_recompute_uses(region);
    return changed;
}

static void phi_remove_edge(JitRegion* region, JitBlockId to, int index);

/*
 * ---------- One exit test a trip ----------
 *
 * A range loop's header tests the count (count != 0 ? body : exit), and the
 * way back from the body has just tested the same count (the last trip
 * writes the loop's variable on its own path): every trip tests it twice.
 * An edge from a block whose dominating branch already decided the header's
 * test goes straight to the successor the header would take (jump
 * threading): the way round the loop then skips the header, which stays the
 * loop's way in, and the last trip's path goes to the exit directly.
 *
 * The header must hold nothing but its phis, the test (the comparison of a
 * phi with a constant) and constants. Where the header's phis are read past
 * the successor (in blocks it reaches without the header), the successor
 * gets a phi of its own (the header's value on the way in, the edge's on the
 * way round) and those reads take it: instructions, phi operands, resume
 * states (copied when a state is also read elsewhere). A read that the new
 * phi would not dominate leaves the edge as it was.
 */
#define THREAD_MAX_PHIS 64

/* Where a header phi is read, for jit_opt_thread_headers: 0 not past the
 * successor, 1 past it and dominated by it, -1 past it, not dominated. */
static int thread_location(const JitOptFlow* flow, const bool* past, JitBlockId target, JitBlockId at) {
    if(!past[at]) return 0;
    return opt_dominates(flow, target, at) ? 1 : -1;
}

static int thread_phi_index(const JitValueId* phis, int count, JitValueId v) {
    for(int i = 0; i < count; i++)
        if(phis[i] == v) return i;
    return -1;
}

/* Does the branch ending a block that dominates `from` decide `cond`
 * (an `op` of a, b)? 1 true, 0 false, -1 not known. */
static int thread_known(const JitRegion* region, JitBlockId from, JitBlockId stop, JitOpcode op, JitValueId a,
                        JitValueId b) {
    JitBlockId at = from;
    for(int step = 0; step < 8; step++) {
        const JitBlock* block = jit_region_block_const(region, at);
        if(block->predecessors.length != 1) return -1;
        const JitBlockId up = c11__getitem(JitBlockId, &block->predecessors, 0);
        if(up == stop || up == at) return -1;
        const JitBlock* q = jit_region_block_const(region, up);
        if(q->insts.length == 0) return -1;
        const JitInst* term = jit_region_inst_const(region, c11_vector__back(JitInstId, &q->insts));
        if(!term->removed && term->op == JIT_OP_BRANCH && term->operands.count == 1 && term->imm.u32 != term->aux) {
            const JitInst* d = defining_inst(region, jit_inst_operands(region, term)[0]);
            int64_t x, y;
            if(d != NULL && d->op == op && d->operands.count == 2 && jit_inst_operands(region, d)[0] == a &&
               (jit_inst_operands(region, d)[1] == b ||
                (const_i64(region, jit_inst_operands(region, d)[1], &x) && const_i64(region, b, &y) && x == y)))
                return at == term->imm.u32 ? 1 : 0;
        }
        at = up;
    }
    return -1;
}

/* Thread the edge pred -> header (pred is predecessor `index` of header) to
 * `target`. False (nothing changed) when a read of a header phi forbids it. */
static bool thread_edge(JitRegion* region, const JitOptFlow* flow, JitBlockId header, JitBlockId pred, int index,
                        JitBlockId target) {
    const int nblocks = region->blocks.length;
    /* Blocks the target reaches without the header. */
    bool past[JIT_OPT_MAX_BLOCKS] = {false};
    JitBlockId work[JIT_OPT_MAX_BLOCKS];
    int count = 0;
    past[target] = true;
    work[count++] = target;
    while(count > 0) {
        const JitBlock* block = jit_region_block_const(region, work[--count]);
        c11__foreach(JitBlockId, &block->successors, s) {
            if(*s == header || past[*s]) continue;
            past[*s] = true;
            work[count++] = *s;
        }
    }
    /* The header's phis and their values on the threaded edge. */
    const JitBlock* h = jit_region_block_const(region, header);
    JitValueId phis[THREAD_MAX_PHIS], on_edge[THREAD_MAX_PHIS];
    JitTypeInfo types[THREAD_MAX_PHIS];
    int nphis = 0;
    c11__foreach(JitInstId, &h->insts, id) {
        const JitInst* inst = jit_region_inst_const(region, *id);
        if(inst->removed || inst->op != JIT_OP_PHI) continue;
        if(nphis == THREAD_MAX_PHIS || inst->operands.count != (uint32_t)h->predecessors.length) return false;
        phis[nphis] = inst->result;
        on_edge[nphis] = jit_inst_operands(region, inst)[index];
        types[nphis] = inst->type;
        nphis++;
    }
    /* Every read: where it is, and whether the new phi takes it (the edge's
     * own operands are reads at its end: the new phis take them). */
    bool wanted[THREAD_MAX_PHIS] = {false};
    for(int b = 0; b < nblocks; b++) {
        const JitBlock* block = jit_region_block_const(region, (JitBlockId)b);
        c11__foreach(JitInstId, &block->insts, id) {
            const JitInst* inst = jit_region_inst_const(region, *id);
            if(inst->removed) continue;
            const JitValueId* ops = jit_inst_operands(region, inst);
            for(uint32_t k = 0; k < inst->operands.count; k++) {
                const int p = thread_phi_index(phis, nphis, ops[k]);
                if(p < 0) continue;
                JitBlockId at = (JitBlockId)b;
                if(inst->op == JIT_OP_PHI) {
                    if(k >= (uint32_t)block->predecessors.length) return false;
                    at = c11__getitem(JitBlockId, &block->predecessors, k);
                }
                const int where = thread_location(flow, past, target, at);
                if(where < 0) return false;
                if(where > 0) wanted[p] = true;
            }
            if(inst->resume_state == JIT_INVALID_STATE) continue;
            const JitState* state = c11__at(JitState, &region->states, inst->resume_state);
            const JitValueId* locals = jit_state_locals(region, state);
            const JitValueId* stack = jit_state_stack(region, state);
            for(uint32_t k = 0; k < state->locals.count + state->stack.count; k++) {
                const JitValueId v = k < state->locals.count ? locals[k] : stack[k - state->locals.count];
                const int p = thread_phi_index(phis, nphis, v);
                if(p < 0) continue;
                const int where = thread_location(flow, past, target, (JitBlockId)b);
                if(where < 0) return false;
                if(where > 0) wanted[p] = true;
            }
        }
    }
    /* The target's predecessors once threaded (rebuild order: by block id). */
    const JitBlock* t = jit_region_block_const(region, target);
    if(t->predecessors.length != 1 || c11__getitem(JitBlockId, &t->predecessors, 0) != header) return false;
    c11__foreach(JitInstId, &t->insts, id) {
        const JitInst* inst = jit_region_inst_const(region, *id);
        if(!inst->removed && inst->op == JIT_OP_PHI) return false;
    }
    const bool edge_first = pred < header;
    /* Its phis, first in the block. */
    JitValueId repl[THREAD_MAX_PHIS];
    for(int p = 0; p < nphis; p++) repl[p] = JIT_INVALID_VALUE;
    FrontendArena* arena = region->use_scratch ? &region->scratch : NULL;
    int placed = 0;
    for(int p = 0; p < nphis; p++) {
        if(!wanted[p]) continue;
        JitBlock* blk = jit_region_block(region, target);
        if(blk->insts.length == 0) return false;
        const JitInst* first = jit_region_inst_const(region, c11__getitem(JitInstId, &blk->insts, 0));
        const JitSourceLocation source = first->source;
        const JitInstId term = c11_vector__back(JitInstId, &blk->insts);
        blk->insts.length--;
        JitBuilder builder;
        jit_builder_init(&builder, region, target);
        jit_builder_set_source(&builder, source.bytecode_ip, source.line);
        const JitValueId ops[2] = {edge_first ? on_edge[p] : phis[p], edge_first ? phis[p] : on_edge[p]};
        JitImmediate none;
        memset(&none, 0, sizeof(none));
        const JitInstId phi = jit_builder_emit(&builder, JIT_OP_PHI, types[p], ops, 2, none, 0);
        blk = jit_region_block(region, target);
        blk->insts.length--;
        const int at = placed++; /* (a macro: the index once) */
        jit_scratch_insert(JitInstId, arena, &blk->insts, at, phi);
        jit_scratch_push(JitInstId, arena, &blk->insts, term);
        repl[p] = jit_region_inst_const(region, phi)->result;
    }
    /* Their operands from the edge: a header phi read there is the new one. */
    const bool edge_past = thread_location(flow, past, target, pred) > 0;
    for(int n = 0; n < placed && edge_past; n++) {
        const JitInst* phi = jit_region_inst_const(region, c11__getitem(JitInstId, &jit_region_block_const(region, target)->insts, n));
        JitValueId* ops = c11__at(JitValueId, &region->operands, phi->operands.offset);
        const int q = thread_phi_index(phis, nphis, ops[edge_first ? 0 : 1]);
        if(q >= 0 && repl[q] != JIT_INVALID_VALUE) ops[edge_first ? 0 : 1] = repl[q];
    }
    /* The reads past the target take its phis. */
    JitStateId* state_copy = NULL;
    const int nstates = region->states.length;
    bool* state_elsewhere = NULL;
    if(nstates > 0) {
        state_copy = malloc(sizeof(JitStateId) * (size_t)nstates);
        state_elsewhere = calloc((size_t)nstates, sizeof(bool));
        if(state_copy == NULL || state_elsewhere == NULL) {
            free(state_copy);
            free(state_elsewhere);
            return false; /* the phis are unread: DCE drops them */
        }
        for(int i = 0; i < nstates; i++) state_copy[i] = JIT_INVALID_STATE;
        /* States also read where the header's values stay. */
        for(int b = 0; b < nblocks; b++) {
            const JitBlock* block = jit_region_block_const(region, (JitBlockId)b);
            const bool takes = past[b] && opt_dominates(flow, target, (JitBlockId)b);
            if(takes) continue;
            c11__foreach(JitInstId, &block->insts, id) {
                const JitInst* inst = jit_region_inst_const(region, *id);
                if(!inst->removed && inst->resume_state != JIT_INVALID_STATE && inst->resume_state < (JitStateId)nstates)
                    state_elsewhere[inst->resume_state] = true;
            }
        }
    }
    for(int b = 0; b < nblocks; b++) {
        const JitBlock* block = jit_region_block_const(region, (JitBlockId)b);
        for(int n = 0; n < block->insts.length; n++) {
            const JitInstId id = c11__getitem(JitInstId, &jit_region_block_const(region, (JitBlockId)b)->insts, n);
            JitInst* inst = jit_region_inst(region, id);
            if(inst->removed) continue;
            block = jit_region_block_const(region, (JitBlockId)b);
            JitValueId* ops = inst->operands.count == 0 ? NULL : c11__at(JitValueId, &region->operands, inst->operands.offset);
            for(uint32_t k = 0; k < inst->operands.count; k++) {
                const int p = thread_phi_index(phis, nphis, ops[k]);
                if(p < 0 || repl[p] == JIT_INVALID_VALUE || ops[k] == repl[p]) continue;
                JitBlockId at = (JitBlockId)b;
                /* the new phis: done above */
                if(inst->op == JIT_OP_PHI && (JitBlockId)b == target) continue;
                if(inst->op == JIT_OP_PHI) {
                    at = c11__getitem(JitBlockId, &block->predecessors, k);
                    if((JitBlockId)b == header && at == pred) continue; /* removed below */
                }
                if(thread_location(flow, past, target, at) > 0) ops[k] = repl[p];
            }
            const JitStateId st = inst->resume_state;
            if(st == JIT_INVALID_STATE || st >= (JitStateId)nstates || !past[b] ||
               !opt_dominates(flow, target, (JitBlockId)b))
                continue;
            const JitState* state = c11__at(JitState, &region->states, st);
            bool reads = false;
            const JitValueId* locals = jit_state_locals(region, state);
            const JitValueId* stack = jit_state_stack(region, state);
            for(uint32_t k = 0; k < state->locals.count + state->stack.count && !reads; k++) {
                const JitValueId v = k < state->locals.count ? locals[k] : stack[k - state->locals.count];
                const int p = thread_phi_index(phis, nphis, v);
                reads = p >= 0 && repl[p] != JIT_INVALID_VALUE;
            }
            if(!reads) continue;
            JitStateId use = st;
            if(state_elsewhere[st]) {
                if(state_copy[st] == JIT_INVALID_STATE) {
                    const uint32_t nl = state->locals.count, ns = state->stack.count;
                    JitValueId* values = malloc(sizeof(JitValueId) * (size_t)(nl + ns + 1));
                    if(values == NULL) continue; /* keeps the state: the header's values, still right on entry */
                    memcpy(values, locals, sizeof(JitValueId) * nl);
                    memcpy(values + nl, stack, sizeof(JitValueId) * ns);
                    state_copy[st] = jit_region_clone_state(region, st, values, nl, values + nl, ns);
                    free(values);
                }
                use = state_copy[st];
                inst = jit_region_inst(region, id);
                inst->resume_state = use;
            }
            JitState* target_state = c11__at(JitState, &region->states, use);
            JitValueId* tl = c11__at(JitValueId, &region->state_values, target_state->locals.offset);
            JitValueId* ts = c11__at(JitValueId, &region->state_values, target_state->stack.offset);
            for(uint32_t k = 0; k < target_state->locals.count; k++) {
                const int p = thread_phi_index(phis, nphis, tl[k]);
                if(p >= 0 && repl[p] != JIT_INVALID_VALUE) tl[k] = repl[p];
            }
            for(uint32_t k = 0; k < target_state->stack.count; k++) {
                const int p = thread_phi_index(phis, nphis, ts[k]);
                if(p >= 0 && repl[p] != JIT_INVALID_VALUE) ts[k] = repl[p];
            }
        }
    }
    free(state_copy);
    free(state_elsewhere);
    /* The edge itself: out of the header's phis, onto the target. */
    phi_remove_edge(region, header, index);
    JitBlock* p = jit_region_block(region, pred);
    JitInst* jump = jit_region_inst(region, c11_vector__back(JitInstId, &p->insts));
    jump->aux = target;
    jit_region_rebuild_cfg(region);
    return true;
}

bool jit_opt_thread_headers(JitRegion* region) {
    if(region->blocks.length <= 1 || region->blocks.length > JIT_OPT_MAX_BLOCKS) return false;
    bool changed = false;
    for(int round = 0; round < 16; round++) {
        JitOptFlow flow;
        if(!opt_flow_init(region, &flow)) break;
        bool done = false;
        for(int hb = 0; hb < region->blocks.length && !done; hb++) {
            if(!flow.reachable[hb] || flow.root[hb]) continue;
            const JitBlock* header = jit_region_block_const(region, (JitBlockId)hb);
            if(header->insts.length == 0 || header->predecessors.length < 2) continue;
            const JitInst* term = jit_region_inst_const(region, c11_vector__back(JitInstId, &header->insts));
            if(term->removed || term->op != JIT_OP_BRANCH || term->operands.count != 1 || term->imm.u32 == term->aux)
                continue;
            /* The test: a phi of the header against a constant, made in the header. */
            const JitValueId cond = jit_inst_operands(region, term)[0];
            const JitInst* test = defining_inst(region, cond);
            if(test == NULL || test->op != JIT_OP_NE_I64 || test->operands.count != 2) continue;
            const JitValueId a = jit_inst_operands(region, test)[0], b = jit_inst_operands(region, test)[1];
            const JitInst* phi = defining_inst(region, a);
            int64_t k;
            if(phi == NULL || phi->op != JIT_OP_PHI || !const_i64(region, b, &k)) continue;
            /* Nothing else in the header: its phis, constants, the test. */
            bool plain = true, phi_here = false, test_here = false;
            c11__foreach(JitInstId, &header->insts, id) {
                const JitInst* inst = jit_region_inst_const(region, *id);
                if(inst->removed || *id == c11_vector__back(JitInstId, &header->insts)) continue;
                if(inst->result == a) phi_here = true;
                else if(inst->result == cond) test_here = true;
                else if(inst->op != JIT_OP_PHI && inst->op != JIT_OP_CONST_I64 && inst->op != JIT_OP_CONST_F64 &&
                        inst->op != JIT_OP_CONST_BOOL)
                    plain = false;
            }
            if(!plain || !phi_here || !test_here || phi->operands.count != (uint32_t)header->predecessors.length) continue;
            /* The test's result read by the branch alone. */
            if(jit_region_value_const(region, cond)->use_count != 1) continue;
            for(int i = 0; i < header->predecessors.length && !done; i++) {
                const JitBlockId pred = c11__getitem(JitBlockId, &header->predecessors, i);
                if(pred == (JitBlockId)hb || !flow.reachable[pred] || !opt_dominates(&flow, (JitBlockId)hb, pred)) continue;
                const JitBlock* p = jit_region_block_const(region, pred);
                if(p->insts.length == 0 || p->successors.length != 1) continue;
                const JitInst* jump = jit_region_inst_const(region, c11_vector__back(JitInstId, &p->insts));
                if(jump->removed || jump->op != JIT_OP_JUMP) continue;
                const JitValueId on_edge = jit_inst_operands(region, phi)[i];
                const int known = thread_known(region, pred, (JitBlockId)hb, JIT_OP_NE_I64, on_edge, b);
                if(known < 0) continue;
                const JitBlockId target = known ? term->imm.u32 : term->aux;
                if(target == (JitBlockId)hb || target == pred) continue;
                if(thread_edge(region, &flow, (JitBlockId)hb, pred, i, target)) {
                    done = changed = true;
                    jit_region_recompute_uses(region);
                }
                header = jit_region_block_const(region, (JitBlockId)hb);
                term = jit_region_inst_const(region, c11_vector__back(JitInstId, &header->insts));
                phi = defining_inst(region, a);
                if(phi == NULL) break;
            }
        }
        if(!done) break;
    }
    if(changed) jit_region_recompute_uses(region);
    return changed;
}

/*
 * Sinking: a pure instruction without an exit whose only use is a phi moves to
 * the end of the predecessor that phi takes it from, when that block is
 * dominated by the instruction's block and no more frequent. The range loop's
 * advance (`next = i + step`, unchecked under RANGE_BOUND) thus leaves the top
 * of the body for the latch: the old value dies at its last use before the
 * new one is defined, and the allocator gives both the same register (no copy
 * at the backedge). Values a resume state names stay where they are.
 */
bool jit_opt_sink(JitRegion* region) {
    if(region->blocks.length <= 1 || region->insts.length > JIT_OPT_MAX_LICM_INSTS) return false;
    JitOptFlow flow;
    if(!opt_flow_init(region, &flow)) return false;
    jit_region_recompute_uses(region);
    JitBlockId owner[JIT_OPT_MAX_LICM_INSTS];
    for(int i = 0; i < region->insts.length; i++) owner[i] = JIT_INVALID_BLOCK;
    c11__foreach(JitBlock, &region->blocks, block) {
        c11__foreach(JitInstId, &block->insts, id) owner[*id] = block->id;
    }
    bool changed = false;
    for(int b = 0; b < region->blocks.length; b++) {
        if(!flow.reachable[b]) continue;
        JitBlock* block = jit_region_block(region, (JitBlockId)b);
        for(int i = 0; i < block->insts.length; i++) {
            const JitInstId id = c11__getitem(JitInstId, &block->insts, i);
            const JitInst* inst = jit_region_inst_const(region, id);
            if(inst->removed || inst->result == JIT_INVALID_VALUE || inst->op == JIT_OP_PHI ||
               inst->effects != JIT_EFFECT_NONE || inst->resume_state != JIT_INVALID_STATE ||
               !jit_opcode_is_pure(inst->op) || inst->op == JIT_OP_CONST_I64 || inst->op == JIT_OP_CONST_F64 ||
               inst->op == JIT_OP_CONST_BOOL)
                continue;
            if(jit_region_value_const(region, inst->result)->use_count == 0) continue;
            /* The one operand use (states are looked at below): a phi, through which predecessor? */
            JitBlockId target = JIT_INVALID_BLOCK;
            bool found = false, other = false;
            for(int ub = 0; ub < region->blocks.length && !other; ub++) {
                const JitBlock* u = jit_region_block_const(region, (JitBlockId)ub);
                c11__foreach(JitInstId, &u->insts, uid) {
                    const JitInst* use = jit_region_inst_const(region, *uid);
                    if(use->removed) continue;
                    const JitValueId* uops = jit_inst_operands(region, use);
                    for(uint32_t n = 0; n < use->operands.count; n++) {
                        if(uops[n] != inst->result) continue;
                        if(use->op != JIT_OP_PHI || found || (int)n >= u->predecessors.length) { other = true; break; }
                        found = true;
                        target = c11__getitem(JitBlockId, &u->predecessors, (int)n);
                    }
                    if(other) break;
                }
            }
            if(other || !found || target == JIT_INVALID_BLOCK || target == (JitBlockId)b) continue;
            if(!flow.reachable[target] || !opt_dominates(&flow, (JitBlockId)b, target)) continue;
            const JitBlock* t = jit_region_block_const(region, target);
            if(t->frequency > block->frequency || t->insts.length == 0) continue;
            /* Resume states naming the value: only those of the target block's
             * own instructions (the moved instruction goes first there). */
            bool state_elsewhere = false;
            if(licm_value_in_state(region, inst->result)) {
                for(int sb = 0; sb < region->insts.length && !state_elsewhere; sb++) {
                    const JitInst* user = jit_region_inst_const(region, (JitInstId)sb);
                    if(user->removed || user->resume_state == JIT_INVALID_STATE || owner[sb] == target) continue;
                    const JitState* state = c11__at(JitState, &region->states, user->resume_state);
                    const JitValueId* lists[2] = {jit_state_locals(region, state), jit_state_stack(region, state)};
                    const uint32_t counts[2] = {state->locals.count, state->stack.count};
                    for(int part = 0; part < 2 && !state_elsewhere; part++)
                        for(uint32_t k = 0; k < counts[part]; k++)
                            if(lists[part][k] == inst->result) { state_elsewhere = true; break; }
                }
            }
            if(state_elsewhere) continue;
            /* Move it to the target's start, after its phis. */
            c11_vector__erase(JitInstId, &block->insts, i);
            JitBlock* tb = jit_region_block(region, target);
            int at = 0;
            while(at < tb->insts.length) {
                const JitInst* first = jit_region_inst_const(region, c11__getitem(JitInstId, &tb->insts, at));
                if(!first->removed && first->op != JIT_OP_PHI) break;
                at++;
            }
            jit_scratch_insert(JitInstId, region->use_scratch ? &region->scratch : NULL, &tb->insts, at, id);
            owner[id] = target;
            i--;
            changed = true;
        }
    }
    return changed;
}

static bool guard_invalidates(const JitInst* inst) {
    /* A list item or instance slot store never writes a frame register. */
    if(inst->removed || inst->op == JIT_OP_ITEM_STORE || inst->op == JIT_OP_FIELD_STORE) return false;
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
 * length or its items pointer. FIELD_STORE writes one instance slot (never a
 * shape, a class or a container): it ends only the typed loads of its own
 * field plan, and inside a block the load of the slot just written through
 * the same register is the value stored. Allocations and calls may move
 * objects (the collector evacuates), so they end it like any other write.
 */
static bool load_forwardable(const JitInst* inst) {
    return !inst->removed && inst->result != JIT_INVALID_VALUE &&
           (inst->op == JIT_OP_LOAD_FIELD || inst->op == JIT_OP_OBJECT_SLOTS || inst->op == JIT_OP_ITEM_ADDR ||
            inst->op == JIT_OP_ITEM_DATA ||
            inst->op == JIT_OP_ITEM_LENGTH || inst->op == JIT_OP_UNPACK_CHECK || inst->op == JIT_OP_CHECK_HEADER);
}

static bool load_clobbered(const JitInst* inst, const JitInst* load) {
    const uint32_t reg = load->aux;
    /* A slot read through an object's storage, a storage read through the
     * object's words (the shape constant alone is an operand of the register
     * form too) and a header checked in registers read no frame register. */
    const bool reads_reg = !(load->op == JIT_OP_LOAD_FIELD && load->operands.count != 0) &&
                           !(load->op == JIT_OP_OBJECT_SLOTS && load->operands.count >= 2) &&
                           load->op != JIT_OP_CHECK_HEADER;
    if(inst->removed || inst->op == JIT_OP_ITEM_STORE) return false;
    /* A poll only counts and leaves (it calls nothing), a safepoint emits
     * nothing: what was read before one is still there after it. Loads were
     * never forwarded around a loop for the poll on its backedge alone. */
    if(inst->op == JIT_OP_POLL || inst->op == JIT_OP_SAFEPOINT) return false;
    if(inst->op == JIT_OP_FIELD_STORE) return field_store_clobbers(inst, load);
    if(inst->op == JIT_OP_STORE_REG) return reads_reg && inst->aux == reg;
    /* ITEM_LOAD without a result copies the item into register aux. */
    if(inst->op == JIT_OP_ITEM_LOAD && inst->result == JIT_INVALID_VALUE) return reads_reg && inst->aux == reg;
    return (inst->effects & (JIT_EFFECT_WRITE_RUNTIME | JIT_EFFECT_WRITE_HEAP | JIT_EFFECT_CALL |
                             JIT_EFFECT_ALLOCATE)) != 0;
}

/*
 * The number FIELD_STORE `store` left in the slot typed LOAD_FIELD `load`
 * reads next (same plan): when both go through the same storage (one
 * OBJECT_SLOTS value: the same object) and the store wrote the very type the
 * load guards. Otherwise the store may be to another object of the shape:
 * INVALID.
 */
static JitValueId field_store_value(const JitRegion* region, const JitInst* store, const JitInst* load) {
    if((store->imm.u64 & JIT_IMM_FIELD_STORE_COPY) != 0 || store->operands.count != 2 ||
       load->operands.count != 1)
        return JIT_INVALID_VALUE;
    const JitValueId* operands = jit_inst_operands(region, store);
    if(operands[0] != jit_inst_operands(region, load)[0]) return JIT_INVALID_VALUE;
    /* The same value type (the builder names the number's) in the same representation. */
    if(JIT_IMM_FIELD_STORE_TYPE(store->imm.u64) != JIT_IMM_FIELD_TYPE(load->imm.u64) ||
       jit_region_value_const(region, operands[1])->type.representation != load->type.representation)
        return JIT_INVALID_VALUE;
    return operands[1];
}

/* No path from instruction source_index of `source` to target_index of
 * `target` runs a clobber of `load` after the source. */
static bool load_paths_clean(const JitRegion* region, JitBlockId source, int source_index, JitBlockId target,
                             int target_index, const JitInst* load) {
    bool visited[JIT_OPT_MAX_BLOCKS][2] = {{false}};
    JitBlockId queue_block[JIT_OPT_MAX_BLOCKS * 2];
    bool queue_dirty[JIT_OPT_MAX_BLOCKS * 2];
    int front = 0, back = 0;
    bool dirty = false;
    const JitBlock* first = jit_region_block_const(region, source);
    for(int i = source_index + 1; i < first->insts.length; i++)
        dirty |= load_clobbered(jit_region_inst_const(region, c11__getitem(JitInstId, &first->insts, i)), load);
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
            dirty |= load_clobbered(jit_region_inst_const(region, c11__getitem(JitInstId, &block->insts, i)), load);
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
                if(!prev->removed && prev->op == JIT_OP_FIELD_STORE && field_store_clobbers(prev, inst)) {
                    const JitValueId stored = field_store_value(region, prev, inst);
                    if(stored != JIT_INVALID_VALUE) changed |= replace_and_remove(region, inst, stored);
                    break;
                }
                if(load_clobbered(prev, inst)) break;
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
                    if(load_paths_clean(region, (JitBlockId)b, j, block->id, i, inst)) {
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
