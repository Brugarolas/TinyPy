#include "tinypy/compiler/hir_source.h"
#include "tinypy/interpreter/regbytecode.h"
#include "tinypy/compiler/hir_version.h"
#include "tinypy/interpreter/regfusion.h"
#include "tinypy/interpreter/regprofile.h"
#include "tinypy/compiler/arena.h"
#include "tinypy/compiler/hir.h"
#include "tinypy/compiler/hir_cfg.h"
#include "tinypy/compiler/hir_control.h"
#include "tinypy/compiler/hir_ssa.h"
#include "tinypy/compiler/hir_parser.h"
#include "tinypy/compiler/hir_opt.h"
#include "tinypy/compiler/hir_ea.h"
#include "tinypy/compiler/hir_class.h"
#include "tinypy/compiler/hir_gvn.h"
#include "tinypy/compiler/hir_regalloc.h"

#include "tinypy/common/utils.h"
#include "tinypy/tinypy.h"

#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#define REG_MAX_REGISTERS 256u
#define HIR_DEAD_REG UINT16_MAX

#if TINYPY_HIR_REQUIRE_DIRECT && (!TINYPY_HIR_GLOBAL_SSA || !TINYPY_HIR_OPTIMIZE)
#error "TINYPY_HIR_REQUIRE_DIRECT requires the SSA lowering pipeline"
#endif

typedef struct RegPatch {
    uint32_t code_index;
    int32_t target_ip;
} RegPatch;

typedef struct RegBuilder {
    FrontendArena* arena;
    RegCode* out;
    const CodeObject* co;
    RegLowerError* error;

    PyHirCfg analysis;
    int32_t* source_to_reg;
    c11_vector /*T=RegPatch*/ patches;

#if !TINYPY_HIR_REQUIRE_DIRECT
    uint16_t* vstack;
    int32_t vdepth;
#endif
    uint16_t stack_base;
    uint16_t temp_base;
    uint16_t alloc_base; /* first non-canonical register, including reusable EA slots */
    uint16_t hoist_reg; /* pinned loop-invariant scalar, below alloc_base */
    uint16_t virtual_base; /* stable scalar slots for the global EA plan */
    /*
     * Temporaries that may not be handed out: those on the virtual stack when
     * the current instruction started (including its operands) plus the ones
     * it allocated. EA slots are also busy while a virtual value is live.
     */
    uint64_t temp_busy[REG_MAX_REGISTERS / 64];
    uint16_t max_reg_plus_one;

    int32_t source_ip;
    /* A preceding store or forwarded load left this global's value in a register. */
    int32_t stored_global_ip;
    int32_t stored_global_line;
    uint16_t stored_global_name;
    uint16_t stored_global_reg;
    uint16_t last_def;
    int32_t last_def_code_index;
    bool last_def_retargetable;
} RegBuilder;

static void set_error(RegLowerError* error,
                      RegLowerStatus status,
                      int32_t ip,
                      const char* fmt,
                      ...) {
    if(error == NULL) return;
    error->status = status;
    error->bytecode_ip = ip;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(error->message, sizeof(error->message), fmt, ap);
    va_end(ap);
}

static bool is_binary_opcode(Opcode op) {
    return op >= OP_BINARY_ADD && op <= OP_COMPARE_GE;
}

void RegCode__ctor(RegCode* self) {
    self->handlers = NULL;
    self->slow_handlers = NULL;
    self->prof_handlers = NULL;
    self->jit_profile_kind = 0;
    self->jit_profile_skip = NULL;
    self->jit_profile_others = 0;
    self->jit_profile_switches = 0;
    self->jit_profile_asks = 0;
    self->jit_profile_fixed = 0;
    self->jit_profile_asked = -1;
    c11_vector__ctor(&self->code, sizeof(RegBytecode));
    c11_vector__ctor(&self->source_ip, sizeof(int32_t));
    c11_vector__ctor(&self->runtime_sites, sizeof(RegRuntimeSite));
    c11_vector__ctor(&self->inline_caches, sizeof(RegInlineCache));
    c11_vector__ctor(&self->profile_sites, sizeof(RegProfileSite));
    c11_vector__ctor(&self->loop_profiles, sizeof(RegLoopProfile));
    self->has_handlers = false;
    self->suspendable = false;
    self->no_jit = false;
    self->nregs = 0;
    self->max_stack = 0;
    self->temp_base = 0;
    self->nlocals = UINT16_MAX;
    self->max_call_window = 0;
    self->inplace_calls = NULL;
    self->fusion = NULL;
    self->trivial_return = 0;
    self->quickened_count = 0;
    self->superinstruction_count = 0;
    self->function_entries = 0;
    self->function_hotness = 0;
    self->function_jit_state = (uint8_t)REG_JIT_COLD;
    self->jit_fast_wanted = 0;
    self->jit_code = NULL;
    self->trace_stores = NULL;
    self->frame_state = NULL;
    self->handler_of = NULL;
    self->try_at = NULL;
    self->try_nodes = NULL;
}

void RegCode__dtor(RegCode* self) {
    if(self->inplace_calls) py_free(self->inplace_calls);
    if(self->fusion) py_free(self->fusion);
    if(self->trace_stores) py_free(self->trace_stores);
    if(self->frame_state) py_free(self->frame_state);
    if(self->handler_of) py_free(self->handler_of);
    if(self->try_at) py_free(self->try_at);
    if(self->try_nodes) py_free(self->try_nodes);
    if(self->handlers) py_free(self->handlers);
    if(self->slow_handlers) py_free(self->slow_handlers);
    if(self->prof_handlers) py_free(self->prof_handlers);
    c11_vector__dtor(&self->code);
    c11_vector__dtor(&self->source_ip);
    c11_vector__dtor(&self->runtime_sites);
    c11_vector__dtor(&self->inline_caches);
    c11_vector__dtor(&self->profile_sites);
    c11_vector__dtor(&self->loop_profiles);
    memset(self, 0, sizeof(*self));
}

RegCode* RegCode__new(void) {
    RegCode* self = py_malloc(sizeof(RegCode));
    if(self) RegCode__ctor(self);
    return self;
}

void RegCode__delete(RegCode* self) {
    if(self == NULL) return;
    RegCode__dtor(self);
    py_free(self);
}

static bool ensure_reg(RegBuilder* b, uint32_t reg) {
    if(reg >= REG_MAX_REGISTERS) {
        set_error(b->error,
                  REG_LOWER_TOO_MANY_REGISTERS,
                  b->source_ip,
                  "register index %u exceeds 8-bit register encoding",
                  reg);
        return false;
    }
    if(reg + 1u > b->max_reg_plus_one) b->max_reg_plus_one = (uint16_t)(reg + 1u);
    return true;
}

static bool temp_is_busy(const RegBuilder* b, uint32_t reg) {
    return (b->temp_busy[reg / 64] >> (reg % 64)) & 1u;
}

static void temp_mark_busy(RegBuilder* b, uint32_t reg) {
    b->temp_busy[reg / 64] |= UINT64_C(1) << (reg % 64);
}

#if !TINYPY_HIR_REQUIRE_DIRECT
/* Instruction boundary: only temporaries still on the virtual stack stay allocated. */
static void reset_temps(RegBuilder* b) {
    memset(b->temp_busy, 0, sizeof(b->temp_busy));
    bool abstract_slot = false;
    for(int32_t i = 0; i < b->vdepth; i++) {
        uint16_t reg = b->vstack[i];
        if(reg == HIR_DEAD_REG) abstract_slot = true;
        else if(reg >= b->alloc_base) temp_mark_busy(b,reg);
    }
    /* A dead slot may denote an EA virtual. Conservatively reserve the
     * scalar family whenever any abstract operand is present. */
    if(abstract_slot)
        for(uint32_t r=b->alloc_base; r<b->temp_base; ++r) temp_mark_busy(b,r);
}

#endif

/* The lowest run of `count` free temporaries. */
static bool alloc_range(RegBuilder* b, uint16_t count, uint16_t* out) {
#if defined(__GNUC__) || defined(__clang__)
    if(count == 1) {
        /* The lowest free temporary: the first clear bit from alloc_base. */
        for(uint32_t w = b->alloc_base / 64u; w < REG_MAX_REGISTERS / 64u; w++) {
            uint64_t free = ~b->temp_busy[w];
            if(w == b->alloc_base / 64u) free &= ~UINT64_C(0) << (b->alloc_base % 64u);
            if(!free) continue;
            const uint32_t reg = w * 64u + (uint32_t)__builtin_ctzll(free);
            temp_mark_busy(b, reg);
            *out = (uint16_t)reg;
            if(reg + 1u > b->max_reg_plus_one) b->max_reg_plus_one = (uint16_t)(reg + 1u);
            return true;
        }
        set_error(b->error, REG_LOWER_TOO_MANY_REGISTERS, b->source_ip,
                  "register-bytecode lowering requires more than %u registers", REG_MAX_REGISTERS);
        return false;
    }
#endif
    uint32_t base = b->alloc_base;
    uint32_t run = 0;
    for(uint32_t reg = b->alloc_base; reg < REG_MAX_REGISTERS && run < count; reg++) {
        if(temp_is_busy(b, reg)) {
            run = 0;
            base = reg + 1;
        } else {
            run++;
        }
    }
    uint32_t end = base + count;
    if(run < count || end > REG_MAX_REGISTERS) {
        set_error(b->error,
                  REG_LOWER_TOO_MANY_REGISTERS,
                  b->source_ip,
                  "register-bytecode lowering requires more than %u registers",
                  REG_MAX_REGISTERS);
        return false;
    }
    for(uint32_t reg = base; reg < end; reg++) temp_mark_busy(b, reg);
    *out = (uint16_t)base;
    if(end > b->max_reg_plus_one) b->max_reg_plus_one = (uint16_t)end;
    return true;
}

static bool alloc_temp(RegBuilder* b, uint16_t* out) { return alloc_range(b, 1, out); }

static bool emit_raw(RegBuilder* b, RegBytecode inst) {
    c11_vector__push(RegBytecode, &b->out->code, inst);
    c11_vector__push(int32_t, &b->out->source_ip, b->source_ip);
    b->last_def_retargetable = false;
    return true;
}

static bool emit_def(RegBuilder* b, RegBytecode inst, uint16_t def, bool retargetable) {
    if(!ensure_reg(b, def)) return false;
    c11_vector__push(RegBytecode, &b->out->code, inst);
    c11_vector__push(int32_t, &b->out->source_ip, b->source_ip);
    b->last_def = def;
    b->last_def_code_index = b->out->code.length - 1;
    b->last_def_retargetable = retargetable;
    return true;
}

static bool emit_move(RegBuilder* b, uint16_t dst, uint16_t src) {
    if(dst == src) return true;
    if(!ensure_reg(b, dst) || !ensure_reg(b, src)) return false;
    return emit_def(b, RBC_ABC(RBC_MOVE, dst, src, 0), dst, true);
}

#if !TINYPY_HIR_REQUIRE_DIRECT
static bool vpush(RegBuilder* b, uint16_t reg) {
    if(b->vdepth >= b->analysis.max_stack + 2) {
        set_error(b->error,
                  REG_LOWER_STACK_MISMATCH,
                  b->source_ip,
                  "virtual stack overflow while lowering");
        return false;
    }
    b->vstack[b->vdepth++] = reg;
    return true;
}

static bool vpop(RegBuilder* b, uint16_t* out) {
    if(b->vdepth <= 0) {
        set_error(b->error,
                  REG_LOWER_STACK_MISMATCH,
                  b->source_ip,
                  "virtual stack underflow while lowering");
        return false;
    }
    *out = b->vstack[--b->vdepth];
    return true;
}

static int count_stack_reg(const RegBuilder* b, uint16_t reg) {
    int count = 0;
    for(int32_t i = 0; i < b->vdepth; i++) {
        if(b->vstack[i] == reg) count++;
    }
    return count;
}

static bool snapshot_stack_aliases(RegBuilder* b, uint16_t reg) {
    bool found = false;
    for(int32_t i = 0; i < b->vdepth; i++) {
        if(b->vstack[i] == reg) {
            found = true;
            break;
        }
    }
    if(!found) return true;

    uint16_t tmp;
    if(!alloc_temp(b, &tmp)) return false;
    if(!emit_move(b, tmp, reg)) return false;
    for(int32_t i = 0; i < b->vdepth; i++) {
        if(b->vstack[i] == reg) b->vstack[i] = tmp;
    }
    return true;
}

static bool retarget_last_def(RegBuilder* b, uint16_t old_reg, uint16_t new_reg) {
    if(!b->last_def_retargetable || b->last_def != old_reg) return false;
    /*
     * Only a temporary's definition may move to another register. A local's
     * value stays observable: `p = f(); q = p` must still assign p.
     */
    if(old_reg < (uint16_t)b->co->nlocals) return false;
    if(count_stack_reg(b, old_reg) != 0) return false;
    if(!ensure_reg(b, new_reg)) return false;

    RegBytecode* inst = c11__at(RegBytecode, &b->out->code, b->last_def_code_index);
    *inst = (*inst & ~0x0000FF00u) | ((uint32_t)new_reg << 8);
    b->last_def = new_reg;
    return true;
}

static bool materialize_stack(RegBuilder* b) {
    const int32_t n = b->vdepth;
    if(n <= 0) return true;

    if(n > (int32_t)(b->alloc_base - b->stack_base)) {
        set_error(b->error, REG_LOWER_STACK_MISMATCH, b->source_ip, "virtual stack overflow");
        return false;
    }
    uint16_t src[REG_MAX_REGISTERS + 2];
    uint16_t dst[REG_MAX_REGISTERS + 2];
    uint8_t pending[REG_MAX_REGISTERS + 2];

    int pending_count = 0;
    for(int32_t i = 0; i < n; i++) {
        src[i] = b->vstack[i];
        dst[i] = (uint16_t)(b->stack_base + i);
        /* A dead SSA slot has no physical value to copy. Live incoming
         * parameters are rooted by the global def/use analysis. */
        pending[i] = (uint8_t)(src[i] != HIR_DEAD_REG && src[i] != dst[i]);
        if(pending[i]) pending_count++;
    }

    while(pending_count > 0) {
        bool progress = false;
        for(int32_t i = 0; i < n; i++) {
            if(!pending[i]) continue;
            bool dst_is_source = false;
            for(int32_t j = 0; j < n; j++) {
                if(i == j || !pending[j]) continue;
                if(src[j] == dst[i]) {
                    dst_is_source = true;
                    break;
                }
            }
            if(dst_is_source) continue;
            if(!emit_move(b, dst[i], src[i])) goto fail;
            pending[i] = 0;
            pending_count--;
            progress = true;
        }
        if(progress) continue;

        int32_t cycle = -1;
        for(int32_t i = 0; i < n; i++) {
            if(pending[i]) {
                cycle = i;
                break;
            }
        }
        c11__rtassert(cycle >= 0);

        uint16_t tmp;
        if(!alloc_temp(b, &tmp)) goto fail;
        if(!emit_move(b, tmp, dst[cycle])) goto fail;
        for(int32_t j = 0; j < n; j++) {
            if(pending[j] && src[j] == dst[cycle]) src[j] = tmp;
        }
    }

    for(int32_t i = 0; i < n; i++)
        if(b->vstack[i] != HIR_DEAD_REG) b->vstack[i] = (uint16_t)(b->stack_base + i);
    return true;

fail:
    return false;
}

#endif

static bool emit_patch(RegBuilder* b, RegBytecode inst, int32_t target_ip) {
    uint32_t index = (uint32_t)b->out->code.length;
    if(!emit_raw(b, inst)) return false;
    RegPatch patch = {index, target_ip};
    FrontendArena__push(RegPatch, b->arena, &b->patches, patch);
    return true;
}

static RegOpcode binary_reg_opcode(Opcode op, uint16_t arg) {
    (void)arg;
    switch(op) {
        case OP_BINARY_ADD: return RBC_ADD;
        case OP_BINARY_SUB: return RBC_SUB;
        case OP_BINARY_MUL: return RBC_MUL;
        case OP_BINARY_TRUEDIV: return RBC_TRUEDIV;
        case OP_BINARY_FLOORDIV: return RBC_FLOORDIV;
        case OP_BINARY_MOD: return RBC_MOD;
        case OP_BINARY_POW: return RBC_POW;
        case OP_BINARY_LSHIFT: return RBC_LSHIFT;
        case OP_BINARY_RSHIFT: return RBC_RSHIFT;
        case OP_BINARY_AND: return RBC_BITAND;
        case OP_BINARY_OR: return RBC_BITOR;
        case OP_BINARY_XOR: return RBC_BITXOR;
        case OP_BINARY_MATMUL: return RBC_MATMUL;
        case OP_COMPARE_LT: return RBC_CMP_LT;
        case OP_COMPARE_LE: return RBC_CMP_LE;
        case OP_COMPARE_EQ: return RBC_CMP_EQ;
        case OP_COMPARE_NE: return RBC_CMP_NE;
        case OP_COMPARE_GT: return RBC_CMP_GT;
        case OP_COMPARE_GE: return RBC_CMP_GE;
        case OP_IS_OP: return arg ? RBC_IS_NOT : RBC_IS;
        case OP_CONTAINS_OP: return arg ? RBC_NOT_CONTAINS : RBC_CONTAINS;
        default: return RBC_NOP;
    }
}

/*
 * Result register for an operation that reads its operands before writing
 * its result: the lowest operand that is a temporary no longer on the stack
 * (so `t = a - 1` feeding a call window needs no copy), else a fresh one.
 */
#if !TINYPY_HIR_REQUIRE_DIRECT
static bool result_reg(RegBuilder* b, uint16_t x, uint16_t y, uint16_t* out) {
    uint16_t best = UINT16_MAX;
    if(x != HIR_DEAD_REG && x >= b->alloc_base && count_stack_reg(b, x) == 0) best = x;
    if(y != UINT16_MAX && y >= b->alloc_base && y < best && count_stack_reg(b, y) == 0) best = y;
    if(best != UINT16_MAX) {
        *out = best;
        return true;
    }
    return alloc_temp(b, out);
}

static bool emit_binary(RegBuilder* b, Opcode op, uint16_t arg) {
    uint16_t rhs, lhs, dst;
    if(!vpop(b, &rhs) || !vpop(b, &lhs) || !result_reg(b, lhs, rhs, &dst)) return false;
    RegOpcode rop = binary_reg_opcode(op, arg);
    if(rop == RBC_NOP) return false;
    if(!emit_def(b, RBC_ABC(rop, dst, lhs, rhs), dst, true)) return false;
    return vpush(b, dst);
}

/*
 * Build the window in place when the stack already holds it: the first entry
 * is a temporary r and every entry i is either r + i itself (and nowhere else
 * on the stack, since the consumer may overwrite its window) or is copied
 * into r + i, which must be a free temporary. No source may sit inside the
 * window at another position, so the copies never clobber a pending source.
 * Calls and literals then reuse the registers their operands were evaluated
 * into instead of copying every operand.
 */
static bool gather_window_in_place(RegBuilder* b, int32_t start, uint16_t count,
                                   uint16_t* out_base) {
    const uint16_t r = b->vstack[start];
    if(r < b->alloc_base || (uint32_t)r + count > REG_MAX_REGISTERS) return false;
    for(uint16_t i = 0; i < count; i++) {
        const uint16_t reg = (uint16_t)(r + i), src = b->vstack[start + i];
        if(src == reg) {
            if(count_stack_reg(b, reg) != 1) return false;
        } else {
            if(temp_is_busy(b, reg)) return false;
            if(src >= r && src < r + count) return false;
        }
    }
    for(uint16_t i = 0; i < count; i++) {
        const uint16_t reg = (uint16_t)(r + i), src = b->vstack[start + i];
        if(src == reg) continue;
        temp_mark_busy(b, reg);
        if(!emit_move(b, reg, src)) return false;
    }
    if((uint32_t)r + count > b->max_reg_plus_one) b->max_reg_plus_one = (uint16_t)(r + count);
    *out_base = r;
    return true;
}

/*
 * Destination of an in-place instruction (A is both its input and output)
 * whose input `src` was just popped: `src` itself when it is a temporary no
 * longer referenced by the stack and the next width - 1 registers are free;
 * otherwise a fresh range with `src` copied into its first register.
 */
static bool inplace_dest(RegBuilder* b, uint16_t src, uint16_t width, uint16_t* out) {
    bool reuse = src >= b->alloc_base && (uint32_t)src + width <= REG_MAX_REGISTERS &&
                 count_stack_reg(b, src) == 0;
    for(uint16_t k = 1; reuse && k < width; k++) reuse = !temp_is_busy(b, (uint32_t)src + k);
    if(reuse) {
        for(uint16_t k = 1; k < width; k++) temp_mark_busy(b, (uint32_t)src + k);
        if((uint32_t)src + width > b->max_reg_plus_one) b->max_reg_plus_one = (uint16_t)(src + width);
        *out = src;
        return true;
    }
    if(!alloc_range(b, width, out)) return false;
    return emit_move(b, *out, src);
}

static bool gather_window(RegBuilder* b,
                          int32_t start,
                          uint16_t count,
                          uint16_t* out_base) {
    if(count == 0) {
        *out_base = 0;
        return true;
    }
    if(gather_window_in_place(b, start, count, out_base)) return true;
    if(b->error && b->error->status != REG_LOWER_OK) return false;
    uint16_t base;
    if(!alloc_range(b, count, &base)) return false;
    for(uint16_t i = 0; i < count; i++) {
        if(!emit_move(b, (uint16_t)(base + i), b->vstack[start + i])) return false;
    }
    *out_base = base;
    return true;
}

static bool lower_instruction(RegBuilder* b, const Bytecode* bc) {
    Opcode op = (Opcode)bc->op;

    if(is_binary_opcode(op) || op == OP_IS_OP || op == OP_CONTAINS_OP)
        return emit_binary(b, op, bc->arg);

    switch(op) {
        case OP_NO_OP: return true;
        case OP_POP_TOP: {
            uint16_t ignored;
            return vpop(b, &ignored);
        }
        case OP_DUP_TOP:
            if(b->vdepth < 1) return false;
            return vpush(b, b->vstack[b->vdepth - 1]);
        case OP_DUP_TOP_TWO:
            if(b->vdepth < 2) return false;
            if(!vpush(b, b->vstack[b->vdepth - 2])) return false;
            return vpush(b, b->vstack[b->vdepth - 2]);
        case OP_ROT_TWO:
            if(b->vdepth < 2) return false;
            {
                uint16_t t = b->vstack[b->vdepth - 1];
                b->vstack[b->vdepth - 1] = b->vstack[b->vdepth - 2];
                b->vstack[b->vdepth - 2] = t;
            }
            return true;
        case OP_ROT_THREE:
            if(b->vdepth < 3) return false;
            {
                uint16_t c = b->vstack[b->vdepth - 1];
                b->vstack[b->vdepth - 1] = b->vstack[b->vdepth - 2];
                b->vstack[b->vdepth - 2] = b->vstack[b->vdepth - 3];
                b->vstack[b->vdepth - 3] = c;
            }
            return true;

        case OP_CAPTURE_NAME: case OP_CAPTURE_SCOPE: return true;
        case OP_SAVE_RETURN: return materialize_stack(b);
        case OP_MAKE_CELL:
            if(!snapshot_stack_aliases(b, bc->arg)) return false;
            return emit_raw(b, RBC_ABC(RBC_MAKE_CELL, bc->arg, 0, 0));
        case OP_LOAD_DEREF: {
            uint16_t dst;
            if(!alloc_temp(b, &dst) || !emit_def(b, RBC_ABX(RBC_LOAD_DEREF, dst, bc->arg), dst, false)) return false;
            return vpush(b, dst);
        }
        case OP_STORE_DEREF: {
            uint16_t value;
            if(!vpop(b, &value)) return false;
            return emit_raw(b, RBC_ABX(RBC_STORE_DEREF, value, bc->arg));
        }
        case OP_DELETE_DEREF: return emit_raw(b, RBC_ABC(RBC_DELETE_DEREF, bc->arg, 0, 0));
        case OP_STORE_CLOSURE: {
            uint16_t value;
            if(!vpop(b, &value)) return false;
            return emit_raw(b, RBC_ABX(RBC_STORE_CLOSURE, value, bc->arg));
        }
        case OP_LOAD_FAST:
            if(bc->arg >= b->co->nlocals) return false;
            if(!PyHirCfg__read_bound(&b->analysis, b->source_ip)) {
                if(!emit_raw(b, RBC_ABC(RBC_CHECK_BOUND, bc->arg, 0, 0))) return false;
            }
            return vpush(b, bc->arg);

        case OP_STORE_FAST: {
            uint16_t value;
            if(bc->arg >= b->co->nlocals || !vpop(b, &value)) return false;
            if(!snapshot_stack_aliases(b, bc->arg)) return false;
            if(retarget_last_def(b, value, bc->arg)) return true;
            return emit_move(b, bc->arg, value);
        }

        case OP_LOAD_CONST:
        case OP_LOAD_NONE:
        case OP_LOAD_TRUE:
        case OP_LOAD_FALSE:
        case OP_LOAD_SMALL_INT:
        case OP_LOAD_NAME_AS_INT:
        case OP_LOAD_ELLIPSIS:
        case OP_LOAD_FUNCTION:
        case OP_LOAD_NULL:
        case OP_LOAD_NONLOCAL:
        case OP_LOAD_GLOBAL:
        case OP_LOAD_NAME:
        case OP_LOAD_CLASS_GLOBAL:
        case OP_IMPORT_PATH:
        case OP_BUILD_BYTES: {
            /*
             * Further consecutive reads can share the stored register only
             * when the entire chain is on one line: tracing may rebind it.
             */
            if(op == OP_LOAD_GLOBAL && b->stored_global_ip == b->source_ip - 1 &&
               b->stored_global_name == bc->arg && !b->analysis.leader[b->source_ip] &&
               (PyHirSource__word(b->co, b->stored_global_ip).op == OP_STORE_GLOBAL ||
                (b->stored_global_line ==
                     PyHirSource__location(b->co, b->stored_global_ip).lineno &&
                 b->stored_global_line ==
                     PyHirSource__location(b->co, b->source_ip).lineno))) {
                b->stored_global_ip = b->source_ip;
                return vpush(b, b->stored_global_reg);
            }
            uint16_t dst;
            if(!alloc_temp(b, &dst)) return false;
            RegBytecode inst;
            switch(op) {
                case OP_LOAD_CONST: inst = RBC_ABX(RBC_LOAD_CONST, dst, bc->arg); break;
                case OP_LOAD_NONE: inst = RBC_ABC(RBC_LOAD_NONE, dst, 0, 0); break;
                case OP_LOAD_TRUE: inst = RBC_ABC(RBC_LOAD_BOOL, dst, 1, 0); break;
                case OP_LOAD_FALSE: inst = RBC_ABC(RBC_LOAD_BOOL, dst, 0, 0); break;
                case OP_LOAD_SMALL_INT:
                    inst = RBC_ASBX(RBC_LOAD_I16, dst, (int16_t)bc->arg);
                    break;
                case OP_LOAD_NAME_AS_INT:
                    inst = RBC_ABX(RBC_LOAD_NAME_INT, dst, bc->arg);
                    break;
                case OP_LOAD_ELLIPSIS: inst = RBC_ABC(RBC_LOAD_ELLIPSIS, dst, 0, 0); break;
                case OP_LOAD_FUNCTION: inst = RBC_ABX(RBC_LOAD_FUNCTION, dst, bc->arg); break;
                case OP_LOAD_NULL: inst = RBC_ABC(RBC_LOAD_NIL, dst, 0, 0); break;
                case OP_LOAD_NONLOCAL: inst = RBC_ABX(RBC_LOAD_NONLOCAL, dst, bc->arg); break;
                case OP_LOAD_GLOBAL: inst = RBC_ABX(RBC_LOAD_GLOBAL, dst, bc->arg); break;
                case OP_LOAD_NAME: inst = RBC_ABX(RBC_LOAD_NAME, dst, bc->arg); break;
                case OP_LOAD_CLASS_GLOBAL:
                    inst = RBC_ABX(RBC_LOAD_CLASS_GLOBAL, dst, bc->arg);
                    break;
                case OP_IMPORT_PATH: inst = RBC_ABX(RBC_IMPORT_PATH, dst, bc->arg); break;
                case OP_BUILD_BYTES: inst = RBC_ABX(RBC_BUILD_BYTES, dst, bc->arg); break;
                default: c11__unreachable();
            }
            if(!emit_def(b, inst, dst, true)) return false;
            return vpush(b, dst);
        }

        case OP_LOAD_ATTR:
        case OP_LOAD_SELF_ATTR: {
            uint16_t object;
            if(op == OP_LOAD_SELF_ATTR) {
                object = 0;
                if(!PyHirCfg__read_bound(&b->analysis, b->source_ip)) {
                    if(!emit_raw(b, RBC_ABC(RBC_CHECK_BOUND, 0, 0, 0))) return false;
                }
            } else if(!vpop(b, &object)) {
                return false;
            }
            uint16_t dst;
            if(!inplace_dest(b, object, 1, &dst)) return false;
            /* In-place: A is both input and output, so its def cannot be retargeted. */
            if(!emit_def(b, RBC_ABX(RBC_LOAD_ATTR, dst, bc->arg), dst, false)) return false;
            return vpush(b, dst);
        }

        case OP_LOAD_METHOD: {
            uint16_t object, base;
            if(!vpop(b, &object) || !inplace_dest(b, object, 2, &base)) return false;
            if(!emit_def(b, RBC_ABX(RBC_LOAD_METHOD, base, bc->arg), base, false)) return false;
            if(!vpush(b, base)) return false;
            return vpush(b, (uint16_t)(base + 1));
        }

        case OP_LOAD_SUBSCR: {
            uint16_t key, object, dst;
            if(!vpop(b, &key) || !vpop(b, &object) || !alloc_temp(b, &dst)) return false;
            if(!emit_def(b, RBC_ABC(RBC_LOAD_SUBSCR, dst, object, key), dst, true)) return false;
            return vpush(b, dst);
        }

        case OP_STORE_GLOBAL:
        case OP_STORE_NAME:
        case OP_END_CLASS:
        case OP_STORE_CLASS_ATTR:
        case OP_ADD_CLASS_ANNOTATION: {
            uint16_t value;
            if(!vpop(b, &value)) return false;
            if(op == OP_STORE_GLOBAL) {
                b->stored_global_ip = b->source_ip;
                b->stored_global_line =
                    PyHirSource__location(b->co, b->source_ip).lineno;
                b->stored_global_name = bc->arg;
                b->stored_global_reg = value;
            }
            RegOpcode rop = op == OP_STORE_GLOBAL      ? RBC_STORE_GLOBAL
                            : op == OP_STORE_NAME      ? RBC_STORE_NAME
                            : op == OP_END_CLASS       ? RBC_END_CLASS
                            : op == OP_STORE_CLASS_ATTR ? RBC_STORE_CLASS_ATTR
                                                       : RBC_ADD_CLASS_ANNOTATION;
            return emit_raw(b, RBC_ABX(rop, value, bc->arg));
        }

        case OP_BEGIN_CLASS: {
            /*
             * The class object stays on the stack for the whole class body and
             * VM::curr_class points at its register, so it must live in its
             * canonical stack slot: block-local temporaries are reused, and
             * leaders inside the body would otherwise move it.
             */
            if(!materialize_stack(b)) return false;
            uint16_t base;
            if(!vpop(b, &base)) return false;
            c11__rtassert(base == (uint16_t)(b->stack_base + b->vdepth));
            if(!emit_def(b, RBC_ABX(RBC_BEGIN_CLASS, base, bc->arg), base, false)) return false;
            return vpush(b, base);
        }

        case OP_PRINT_EXPR:
        case OP_POP_IMPORT_STAR:
        case OP_WITH_EXIT: {
            uint16_t value;
            if(!vpop(b, &value)) return false;
            RegOpcode rop = op == OP_PRINT_EXPR        ? RBC_PRINT_EXPR
                            : op == OP_POP_IMPORT_STAR ? RBC_IMPORT_STAR
                                                       : RBC_WITH_EXIT;
            return emit_raw(b, RBC_ABC(rop, value, 0, 0));
        }

        case OP_WITH_ENTER: {
            // [expr] -> [expr, expr.__enter__()]
            uint16_t dst;
            if(b->vdepth < 1 || !alloc_temp(b, &dst)) return false;
            if(!emit_def(b, RBC_ABC(RBC_WITH_ENTER, dst, b->vstack[b->vdepth - 1], 0), dst, true))
                return false;
            return vpush(b, dst);
        }

        case OP_DELETE_NAME: return emit_raw(b, RBC_ABX(RBC_DELETE_NAME, 0, bc->arg));

        case OP_UNARY_STAR: {
            uint16_t src, dst;
            if(bc->arg > 255u || !vpop(b, &src) || !alloc_temp(b, &dst)) return false;
            if(!emit_def(b, RBC_ABC(RBC_UNARY_STAR, dst, src, bc->arg), dst, true)) return false;
            return vpush(b, dst);
        }

        case OP_SET_ADD: {
            // [set, iter, value] -> [set, iter]
            if(b->vdepth < 3) return false;
            uint16_t value;
            if(!vpop(b, &value)) return false;
            uint16_t set = b->vstack[b->vdepth - 2];
            return emit_raw(b, RBC_ABC(RBC_SET_ADD, set, value, 0));
        }

        case OP_STORE_ATTR:
        case OP_STORE_SELF_ATTR: {
            // STORE_ATTR A, Bx reads the window [value, object] = R[A], R[A + 1]
            if(op == OP_STORE_SELF_ATTR) {
                if(b->vdepth < 1) return false;
                if(!PyHirCfg__read_bound(&b->analysis, b->source_ip)) {
                    if(!emit_raw(b, RBC_ABC(RBC_CHECK_BOUND, 0, 0, 0))) return false;
                }
                if(!vpush(b, 0)) return false;  // self, as if it had been pushed
            }
            if(b->vdepth < 2) return false;
            uint16_t base;
            if(!gather_window(b, b->vdepth - 2, 2, &base)) return false;
            b->vdepth -= 2;
            return emit_raw(b, RBC_ABX(RBC_STORE_ATTR, base, bc->arg));
        }

        case OP_STORE_SUBSCR: {
            uint16_t key, object, value;
            if(!vpop(b, &key) || !vpop(b, &object) || !vpop(b, &value)) return false;
            return emit_raw(b, RBC_ABC(RBC_STORE_SUBSCR, value, object, key));
        }

        case OP_DELETE_FAST:
            if(bc->arg >= b->co->nlocals) return false;
            if(!snapshot_stack_aliases(b, bc->arg)) return false;
            return emit_raw(b, RBC_ABX(RBC_DELETE_FAST, bc->arg, 0));
        case OP_DELETE_GLOBAL: return emit_raw(b, RBC_ABX(RBC_DELETE_GLOBAL, 0, bc->arg));
        case OP_DELETE_ATTR: {
            // [object] -> []
            uint16_t object;
            if(!vpop(b, &object)) return false;
            return emit_raw(b, RBC_ABX(RBC_DELETE_ATTR, object, bc->arg));
        }
        case OP_DELETE_SUBSCR: {
            uint16_t key, object;
            if(!vpop(b, &key) || !vpop(b, &object)) return false;
            return emit_raw(b, RBC_ABC(RBC_DELETE_SUBSCR, object, key, 0));
        }

        case OP_MATCH_PATTERN: {
            uint16_t recipe, subject, dst;
            if(!vpop(b, &recipe) || !vpop(b, &subject) || !alloc_temp(b, &dst)) return false;
            if(!emit_def(b, RBC_ABC(RBC_MATCH_PATTERN, dst, subject, recipe), dst, true)) return false;
            return vpush(b, dst);
        }
        case OP_BUILD_IMAG: {
            uint16_t value, dst;
            if(!vpop(b, &value) || !inplace_dest(b, value, 1, &dst)) return false;
            /* In-place: A is both input and output, so its def cannot be retargeted. */
            if(!emit_def(b, RBC_ABC(RBC_BUILD_IMAG, dst, 0, 0), dst, false)) return false;
            return vpush(b, dst);
        }

        case OP_BUILD_TUPLE:
        case OP_BUILD_LIST:
        case OP_BUILD_SET:
        case OP_BUILD_STRING: {
            uint16_t count = bc->arg;
            if(count > 255u || b->vdepth < count) return false;
            int32_t start = b->vdepth - count;
            uint16_t base = 0;
            if(!gather_window(b, start, count, &base)) return false;
            b->vdepth = start;
            uint16_t dst;
            if(!alloc_temp(b, &dst)) return false;
            RegOpcode rop = op == OP_BUILD_TUPLE ? RBC_BUILD_TUPLE
                              : op == OP_BUILD_LIST ? RBC_BUILD_LIST
                              : op == OP_BUILD_SET  ? RBC_BUILD_SET
                                                    : RBC_BUILD_STRING;
            if(!emit_def(b, RBC_ABC(rop, dst, base, count), dst, true)) return false;
            return vpush(b, dst);
        }

        case OP_BUILD_DICT: {
            uint16_t pairs = bc->arg;
            uint32_t values = (uint32_t)pairs * 2u;
            if(pairs > 127u || b->vdepth < (int32_t)values) return false;
            int32_t start = b->vdepth - (int32_t)values;
            uint16_t base = 0;
            if(!gather_window(b, start, (uint16_t)values, &base)) return false;
            b->vdepth = start;
            uint16_t dst;
            if(!alloc_temp(b, &dst)) return false;
            if(!emit_def(b, RBC_ABC(RBC_BUILD_DICT, dst, base, pairs), dst, true)) return false;
            return vpush(b, dst);
        }

        case OP_BUILD_SLICE: {
            uint16_t step, stop, start, base;
            if(!vpop(b, &step) || !vpop(b, &stop) || !vpop(b, &start) ||
               !alloc_range(b, 3, &base))
                return false;
            if(!emit_move(b, base, start) || !emit_move(b, base + 1, stop) ||
               !emit_move(b, base + 2, step))
                return false;
            if(!emit_def(b, RBC_ABC(RBC_BUILD_SLICE, base, 0, 0), base, false)) return false;
            return vpush(b, base);
        }

        case OP_UNARY_NEGATIVE:
        case OP_UNARY_NOT:
        case OP_UNARY_INVERT:
        case OP_UNARY_POSITIVE:
        case OP_GET_ITER: {
            uint16_t src, dst;
            if(!vpop(b, &src) || !result_reg(b, src, UINT16_MAX, &dst)) return false;
            RegOpcode rop = op == OP_UNARY_NEGATIVE ? RBC_NEG
                              : op == OP_UNARY_NOT   ? RBC_NOT
                              : op == OP_UNARY_INVERT ? RBC_INVERT
                              : op == OP_UNARY_POSITIVE ? RBC_POS
                                                      : RBC_GET_ITER;
            if(!emit_def(b, RBC_ABC(rop, dst, src, 0), dst, true)) return false;
            return vpush(b, dst);
        }

        case OP_FORMAT_STRING: {
            uint16_t src, dst;
            if(!vpop(b, &src) || !inplace_dest(b, src, 1, &dst)) return false;
            /* In-place: A is both input and output, so its def cannot be retargeted. */
            if(!emit_def(b, RBC_ABX(RBC_FORMAT_STRING, dst, bc->arg), dst, false)) return false;
            return vpush(b, dst);
        }

        case OP_CALL:
        case OP_CALL_VARGS: {
            uint16_t argc = bc->arg & 0xFFu;
            uint16_t kwargc = bc->arg >> 8;
            uint32_t window = 2u + argc + kwargc * 2u;
            if(window > 255u || b->vdepth < (int32_t)window) return false;
            int32_t start = b->vdepth - (int32_t)window;
            uint16_t base;
            if(!gather_window(b, start, (uint16_t)window, &base)) return false;
            if(window > b->out->max_call_window) b->out->max_call_window = (uint16_t)window;
            bool can_lend = op == OP_CALL && kwargc == 0 && base >= b->temp_base;
            for(int32_t i = 0; can_lend && i < start; i++)
                if(b->vstack[i] >= base) can_lend = false;
            if(can_lend) {
                if(b->out->inplace_calls == NULL) {
                    b->out->inplace_calls = py_malloc((size_t)b->co->source_words.length);
                    if(b->out->inplace_calls == NULL) {
                        set_error(b->error, REG_LOWER_OOM, b->source_ip,
                                  "out of memory recording call-window liveness");
                        return false;
                    }
                    memset(b->out->inplace_calls, 0, (size_t)b->co->source_words.length);
                }
                b->out->inplace_calls[b->source_ip] = 1;
            }
            b->vdepth = start;
            RegOpcode rop = op == OP_CALL ? RBC_CALL : RBC_CALL_VARGS;
            if(!emit_def(b, RBC_ABC(rop, base, argc, kwargc), base, false)) return false;
            return vpush(b, base);
        }

        case OP_LIST_APPEND: {
            if(b->vdepth < 3) return false;
            uint16_t value;
            if(!vpop(b, &value)) return false;
            uint16_t list = b->vstack[b->vdepth - 2];
            return emit_raw(b, RBC_ABC(RBC_LIST_APPEND, list, value, 0));
        }

        case OP_DICT_ADD: {
            if(b->vdepth < 4) return false;
            uint16_t value, key;
            if(!vpop(b, &value) || !vpop(b, &key)) return false;
            uint16_t dict = b->vstack[b->vdepth - 2];
            return emit_raw(b, RBC_ABC(RBC_DICT_ADD, dict, key, value));
        }

        case OP_UNPACK_SEQUENCE: {
            if(bc->arg > 255u) return false;
            uint16_t src, base;
            if(!vpop(b, &src) || !alloc_range(b, bc->arg, &base)) return false;
            if(!emit_def(b, RBC_ABC(RBC_UNPACK_SEQUENCE, base, src, (uint8_t)bc->arg), base, false))
                return false;
            for(uint16_t i = bc->arg; i > 0; i--) {
                if(!vpush(b, (uint16_t)(base + i - 1))) return false;
            }
            return true;
        }

        case OP_UNPACK_EX: {
            const uint8_t prefix = bc->arg & 255u, suffix = bc->arg >> 8;
            uint32_t outputs = (uint32_t)prefix + suffix + 1u;
            if(outputs > 255u) return false;
            uint16_t src, base;
            if(!vpop(b, &src) || !alloc_range(b, (uint16_t)outputs, &base)) return false;
            if(!emit_def(b, RBC_ABC(RBC_MOVE, base, src, 0), base, false) ||
               !emit_raw(b, RBC_ABC(RBC_UNPACK_EX, base, suffix, prefix)))
                return false;
            for(uint16_t i = outputs; i > 0; i--) {
                if(!vpush(b, (uint16_t)(base + i - 1))) return false;
            }
            return true;
        }

        case OP_JUMP_FORWARD:
        case OP_LOOP_CONTINUE:
        case OP_LOOP_BREAK:
            if(!materialize_stack(b)) return false;
            return emit_patch(b,
                              RBC_ASBX(RBC_JUMP, 0, 0),
                              b->source_ip + (int16_t)bc->arg);

        case OP_POP_JUMP_IF_FALSE:
        case OP_POP_JUMP_IF_TRUE: {
            /*
             * The branch pops the condition on both edges, so only the stack
             * below it must be canonical at the targets. Copy the condition
             * aside first if materializing would overwrite its register.
             */
            uint16_t cond;
            if(!vpop(b, &cond)) return false;
            for(int32_t i = 0; i < b->vdepth; i++) {
                if(cond == (uint16_t)(b->stack_base + i) && b->vstack[i] != cond) {
                    uint16_t tmp;
                    if(!alloc_temp(b, &tmp) || !emit_move(b, tmp, cond)) return false;
                    cond = tmp;
                    break;
                }
            }
            if(!materialize_stack(b)) return false;
            RegOpcode rop = op == OP_POP_JUMP_IF_FALSE ? RBC_JUMP_IF_FALSE : RBC_JUMP_IF_TRUE;
            return emit_patch(b,
                              RBC_ASBX(rop, cond, 0),
                              b->source_ip + (int16_t)bc->arg);
        }

        case OP_JUMP_IF_TRUE_OR_POP:
        case OP_JUMP_IF_FALSE_OR_POP: {
            if(!materialize_stack(b) || b->vdepth < 1) return false;
            uint16_t cond = b->vstack[b->vdepth - 1];
            RegOpcode rop = op == OP_JUMP_IF_TRUE_OR_POP ? RBC_JUMP_IF_TRUE_OR_POP
                                                         : RBC_JUMP_IF_FALSE_OR_POP;
            if(!emit_patch(b,
                           RBC_ASBX(rop, cond, 0),
                           b->source_ip + (int16_t)bc->arg))
                return false;
            b->vdepth--;
            return true;
        }

        case OP_SHORTCUT_IF_FALSE_OR_POP: {
            if(!materialize_stack(b) || b->vdepth < 2) return false;
            uint16_t base = b->vstack[b->vdepth - 2];
            if(!emit_patch(b,
                           RBC_ASBX(RBC_SHORTCUT_IF_FALSE_OR_POP, base, 0),
                           b->source_ip + (int16_t)bc->arg))
                return false;
            b->vdepth--;
            return true;
        }

        case OP_POP_JUMP_IF_NOT_MATCH: {
            if(!materialize_stack(b) || b->vdepth < 2) return false;
            uint16_t base = b->vstack[b->vdepth - 2];
            if(!emit_patch(b,
                           RBC_ASBX(RBC_JUMP_IF_NOT_MATCH, base, 0),
                           b->source_ip + (int16_t)bc->arg))
                return false;
            b->vdepth -= 2;
            return true;
        }

        case OP_FOR_ITER: {
            if(!materialize_stack(b) || b->vdepth < 1) return false;
            uint16_t iterator = b->vstack[b->vdepth - 1];
            if(iterator + 1u >= REG_MAX_REGISTERS) return false;
            if(!emit_patch(b,
                           RBC_ASBX(RBC_FOR_ITER, iterator, 0),
                           b->source_ip + (int16_t)bc->arg))
                return false;
            return vpush(b, (uint16_t)(iterator + 1));
        }

        case OP_BEGIN_TRY: {
            /* The handler entry sees the canonical stack below the try depth. */
            if(!materialize_stack(b)) return false;
            int32_t iblock = PyHirSource__location(b->co, b->source_ip).iblock;
            int32_t handler = c11__getitem(CodeBlock, &b->co->blocks, iblock).end;
            return emit_patch(b, RBC_ASBX(RBC_BEGIN_TRY, 0, 0), handler);
        }
        case OP_END_TRY: return emit_raw(b, RBC_ABC(RBC_END_TRY, 0, 0, 0));
        case OP_HANDLE_EXCEPTION: return emit_raw(b, RBC_ABC(RBC_HANDLE_EXCEPTION, 0, 0, 0));
        case OP_RE_RAISE: return emit_raw(b, RBC_ABC(RBC_RE_RAISE, 0, 0, 0));
        case OP_RAISE_CURRENT: return emit_raw(b, RBC_ABC(RBC_RAISE, 0, 3, 0));
        case OP_PUSH_EXCEPTION:
        case OP_YIELD_RESUME: {
            uint16_t dst;
            if(!alloc_temp(b, &dst)) return false;
            RegOpcode rop = op == OP_PUSH_EXCEPTION ? RBC_PUSH_EXCEPTION : RBC_YIELD_RESUME;
            if(!emit_def(b, RBC_ABC(rop, dst, 0, 0), dst, true)) return false;
            return vpush(b, dst);
        }
        case OP_YIELD_VALUE: {
            uint16_t value = 0;
            if(bc->arg != 1 && !vpop(b, &value)) return false;
            b->out->suspendable = true;
            return emit_raw(b, RBC_ABC(RBC_YIELD, value, bc->arg == 1, 0));
        }
        case OP_AWAIT:
        case OP_YIELD_FROM: {
            uint16_t src, dst;
            if(!vpop(b, &src) || !inplace_dest(b, src, 1, &dst)) return false;
            b->out->suspendable = true;
            if(!emit_def(b, RBC_ABC(RBC_AWAIT, dst, 0, 0), dst, false)) return false;
            return vpush(b, dst);
        }
        case OP_GET_AWAITABLE:
        case OP_GET_AITER:
        case OP_EXCEPTION_MATCH: {
            uint16_t src, dst;
            if(!vpop(b, &src) || !alloc_temp(b, &dst)) return false;
            RegOpcode rop = op == OP_GET_AWAITABLE ? RBC_GET_AWAITABLE :
                            op == OP_GET_AITER ? RBC_GET_AITER : RBC_EXCEPTION_MATCH;
            if(!emit_def(b, RBC_ABC(rop, dst, src, 0), dst, true)) return false;
            return vpush(b, dst);
        }
        case OP_GET_ANEXT: {
            uint16_t dst;
            if(b->vdepth < 1 || !alloc_temp(b, &dst)) return false;
            if(!emit_def(b, RBC_ABC(RBC_GET_ANEXT, dst, b->vstack[b->vdepth-1], 0), dst, true)) return false;
            return vpush(b, dst);
        }
        case OP_END_ASYNC_FOR:
            if(!materialize_stack(b) || b->vdepth < 1) return false;
            b->vdepth--;
            return emit_patch(b, RBC_ASBX(RBC_END_ASYNC_FOR, 0, 0), b->source_ip + (int16_t)bc->arg);
        case OP_ASYNC_WITH_ENTER: {
            uint16_t manager, base;
            if(!vpop(b, &manager) || !alloc_range(b, 3, &base)) return false;
            if(!emit_raw(b, RBC_ABC(RBC_ASYNC_WITH_ENTER, base, manager, bc->arg & 1))) return false;
            return vpush(b, base) && vpush(b, base+1) && vpush(b, base+2);
        }
        case OP_ASYNC_WITH_EXIT: {
            if(b->vdepth < ((bc->arg & 2) ? 3 : 2)) return false;
            if(bc->arg & 2) {
                uint16_t value = b->vstack[b->vdepth-1];
                b->vstack[b->vdepth-1] = b->vstack[b->vdepth-2];
                b->vstack[b->vdepth-2] = b->vstack[b->vdepth-3];
                b->vstack[b->vdepth-3] = value;
            }
            if(!materialize_stack(b)) return false;
            uint16_t base = b->vstack[b->vdepth-2];
            b->vdepth--;
            return emit_raw(b, RBC_ABC(RBC_ASYNC_WITH_EXIT, base, bc->arg & 1, 0));
        }

        case OP_RETURN_VALUE:
            if(bc->arg == BC_NOARG) {
                uint16_t value;
                if(!vpop(b, &value)) return false;
                return emit_raw(b, RBC_ABC(RBC_RETURN, value, 0, 0));
            }
            return emit_raw(b, RBC_ABC(RBC_RETURN_NONE, 0, 0, 0));

        case OP_RAISE: {
            uint16_t value;
            if(!vpop(b, &value)) return false;
            return emit_raw(b, RBC_ABC(RBC_RAISE, value, 0, 0));
        }
        case OP_RAISE_ASSERT: {
            if(!bc->arg) return emit_raw(b, RBC_ABC(RBC_RAISE, 0, 2, 0));
            uint16_t message;
            if(!vpop(b, &message)) return false;
            return emit_raw(b, RBC_ABC(RBC_RAISE, message, 1, 0));
        }

        default: return false;
    }
}

#endif

#if TINYPY_ENABLE_HIR
#include "hir_lower.inc"
#endif

/* Lowered code lives as long as its function: drop the growth slack of its
 * per-instruction vectors (code, source IPs; runtime sites are sized exactly). */
static void shrink_vector(c11_vector* v) {
    if(v->length <= 0 || v->capacity - v->length < 4) return;
    void* data = py_realloc(v->data, (size_t)v->length * (size_t)v->elem_size);
    if(data == NULL) return;
    v->data = data;
    v->capacity = v->length;
}

static bool prepare_runtime(RegCode* code, const CodeObject* co, RegLowerError* error,
                            FrontendArena* arena, bool hir_rewritten, bool fresh_lowering, const uint8_t* quiet);

/*
 * RegCode::handler_of, try_at and try_nodes: a forward walk from pc 0 carrying
 * the try entries open at each pc (handler pc, and whether its
 * HANDLE_EXCEPTION has run), which must be the same on every path to a pc.
 * BEGIN_TRY pushes an open entry, on its way on and at its handler (the
 * frame's entry exists there, its exception not yet moved into it);
 * HANDLE_EXCEPTION marks the top entry handling; END_TRY pops it. An
 * exception raised at a pc lands in the innermost open entry's handler
 * (Frame__find_handler drops the handling ones above it), whose own state
 * must be those entries up to it. Nothing set when a merge or a handler
 * disagrees, the nesting is too deep, or memory ran out: the body stays
 * interpreted.
 */
#define REG_HANDLER_MAX_DEPTH 20
#define REG_HANDLER_HANDLING 0x40000000

static int reg_handler_targets(const RegCode* code, int pc, int targets[3], int* width) {
    const RegBytecode inst = c11__getitem(RegBytecode, &code->code, pc);
    const RegOpcode op = RBC_OP(inst);
    *width = 1;
    int n = 0;
    switch(op) {
        case RBC_JUMP: targets[n++] = pc + RBC_SBX(inst); return n;
        case RBC_RETURN: case RBC_RETURN_NONE: case RBC_RAISE: case RBC_RE_RAISE: return 0;
        case RBC_FOR_ITER: case RBC_FOR_GENERATOR: case RBC_FOR_ARRAY2D: case RBC_FOR_LIST:
        case RBC_FOR_TUPLE: case RBC_FOR_DICT: case RBC_FOR_DICT_UNPACK: case RBC_FOR_UNPACK: case RBC_FOR_RANGE:
        case RBC_FOR_STR: case RBC_JUMP_IF_FALSE: case RBC_JUMP_IF_TRUE: case RBC_JUMP_IF_TRUE_OR_POP:
        case RBC_JUMP_IF_FALSE_OR_POP: case RBC_SHORTCUT_IF_FALSE_OR_POP: case RBC_JUMP_IF_NOT_MATCH:
        case RBC_END_ASYNC_FOR:
            targets[n++] = pc + RBC_SBX(inst);
            break;
        case RBC_CMP_BRANCH: case RBC_CMP_I8_BRANCH: {
            if(pc + 1 >= code->code.length) return -1;
            const RegBytecode ext = c11__getitem(RegBytecode, &code->code, pc + 1);
            *width = 2;
            targets[n++] = pc + 1 + RBC_SBX(ext);
            targets[n++] = pc + 2 + RBC_A(ext);
            return n;
        }
        default: break;
    }
    targets[n++] = pc + *width;
    return n;
}

/*
 * Is suspendable code worth compiling? When a loop of it (a backward branch's
 * span) never suspends: its back edges ask the JIT (a long loop between two
 * yields). Or when a loop suspends only by `yield` (no await: an async
 * generator's or coroutine's steps stay the interpreter's) with work enough
 * per trip besides it: every resumption then enters native code where the
 * yield left it (the region's side entry after YIELD_RESUME) and leaves at
 * the next yield, which costs more than the interpreter's resumption when a
 * trip does little (TINYPY_JIT_RESUME_WORK operations, measured). Code that
 * is neither stays interpreted, and its back edges ask nothing.
 */
#ifndef TINYPY_JIT_RESUME_WORK
#define TINYPY_JIT_RESUME_WORK 8
#endif
static bool reg_work_op(RegOpcode op) {
    return (op >= RBC_ADD && op <= RBC_CMP_GE) || (op >= RBC_ADD_INT && op <= RBC_CMP_GE_NUM) ||
           (op >= RBC_ADD_I8 && op <= RBC_CMP_GE_I8) || op == RBC_LOAD_SUBSCR || op == RBC_STORE_SUBSCR ||
           op == RBC_LOAD_ATTR || op == RBC_STORE_ATTR || op == RBC_CMP_BRANCH || op == RBC_CMP_I8_BRANCH;
}

static bool reg_quiet_loop(const RegCode* code) {
    const int length = code->code.length;
    const char* knob = getenv("TINYPY_JIT_RESUME_WORK");
    const int resume_work = knob != NULL && knob[0] != '\0' ? atoi(knob) : TINYPY_JIT_RESUME_WORK;
    for(int pc = 0; pc < length;) {
        int targets[3], width;
        const int count = reg_handler_targets(code, pc, targets, &width);
        for(int k = 0; k < count; k++) {
            const int t = targets[k];
            if(t < 0 || t > pc) continue;
            bool quiet = true, awaits = false;
            int work = 0;
            for(int q = t; q <= pc; q++) {
                const RegOpcode op = RBC_OP(c11__getitem(RegBytecode, &code->code, q));
                if(op == RBC_YIELD || op == RBC_YIELD_RESUME) quiet = false;
                if(op == RBC_AWAIT || op == RBC_GET_AWAITABLE || op == RBC_GET_ANEXT || op == RBC_END_ASYNC_FOR)
                    awaits = true;
                work += reg_work_op(op) ? 1 : 0;
            }
            if(quiet && !awaits) return true;
            if(!awaits && resume_work >= 0 && work >= resume_work) return true;
        }
        pc += width > 0 ? width : 1;
    }
    return false;
}

static void reg_handler_table(RegCode* code) {
    const int length = code->code.length;
    if(length <= 0 || length >= INT32_MAX / REG_HANDLER_MAX_DEPTH) return;
    int8_t* depth = py_malloc((size_t)length);
    int32_t* entries = py_malloc(sizeof(int32_t) * (size_t)length * REG_HANDLER_MAX_DEPTH);
    int* work = py_malloc(sizeof(int) * (size_t)length);
    int32_t* out = py_malloc(sizeof(int32_t) * (size_t)length);
    uint16_t* at = py_malloc(sizeof(uint16_t) * (size_t)length);
    int* node_of = py_malloc(sizeof(int) * (size_t)length * 2); /* handler pc (x2 + handling) -> node */
    RegTryNode* nodes = NULL;
    int node_count = 1, node_capacity = 0;
    bool ok = depth != NULL && entries != NULL && work != NULL && out != NULL && at != NULL && node_of != NULL;
    if(ok) memset(depth, -1, (size_t)length);
    int top = 0;
#define STATE(pc) (entries + (size_t)(pc) * REG_HANDLER_MAX_DEPTH)
    /* Reach `to` with the `n` entries `from`: the same as before, or the first time. */
#define REACH(to, from, n)                                                                         \
    do {                                                                                           \
        const int _to = (to), _n = (n);                                                            \
        if(_to < 0 || _to >= length) { ok = false; break; }                                        \
        if(depth[_to] < 0) {                                                                       \
            depth[_to] = (int8_t)_n;                                                               \
            memcpy(STATE(_to), (from), sizeof(int32_t) * (size_t)_n);                              \
            work[top++] = _to;                                                                     \
        } else if(depth[_to] != _n || memcmp(STATE(_to), (from), sizeof(int32_t) * (size_t)_n) != 0) { \
            ok = false;                                                                            \
        }                                                                                          \
    } while(0)
    const int32_t none[1] = {0};
    if(ok) REACH(0, none, 0);
    while(ok && top > 0) {
        const int pc = work[--top];
        int32_t state[REG_HANDLER_MAX_DEPTH];
        int n = depth[pc];
        memcpy(state, STATE(pc), sizeof(int32_t) * (size_t)n);
        const RegBytecode inst = c11__getitem(RegBytecode, &code->code, pc);
        switch(RBC_OP(inst)) {
            case RBC_BEGIN_TRY:
                if(n == REG_HANDLER_MAX_DEPTH) { ok = false; break; }
                state[n++] = pc + RBC_SBX(inst);
                REACH(pc + RBC_SBX(inst), state, n);
                break;
            case RBC_HANDLE_EXCEPTION:
                if(n == 0 || state[n - 1] != pc) { ok = false; break; }
                state[n - 1] |= REG_HANDLER_HANDLING;
                break;
            case RBC_END_TRY:
                if(n == 0) ok = false;
                else n--;
                break;
            default: break;
        }
        if(!ok) break;
        int targets[3], width;
        const int count = reg_handler_targets(code, pc, targets, &width);
        if(count < 0) { ok = false; break; }
        for(int k = 0; k < count && ok; k++) REACH(targets[k], state, n);
    }
    /* Each pc's handler (the handler's own entries must agree) and its stack
     * of entries as a node: one per handler and state, its parent the same
     * on every path (block nesting). */
    if(ok) for(int i = 0; i < length * 2; i++) node_of[i] = 0;
    for(int pc = 0; ok && pc < length; pc++) {
        out[pc] = -1;
        at[pc] = 0;
        if(depth[pc] < 0) continue;
        const int32_t* state = STATE(pc);
        for(int i = depth[pc] - 1; i >= 0; i--) {
            if(state[i] & REG_HANDLER_HANDLING) continue;
            const int h = state[i];
            if(h < 0 || h >= length || depth[h] != i + 1 || memcmp(STATE(h), state, sizeof(int32_t) * (size_t)(i + 1)) != 0)
                ok = false;
            out[pc] = h;
            break;
        }
        int parent = 0;
        for(int i = 0; ok && i < depth[pc]; i++) {
            const int h = state[i] & ~REG_HANDLER_HANDLING;
            const int key = 2 * h + ((state[i] & REG_HANDLER_HANDLING) ? 1 : 0);
            if(h < 0 || h >= length) { ok = false; break; }
            if(node_of[key] == 0) {
                if(node_count >= UINT16_MAX) { ok = false; break; }
                if(node_count >= node_capacity) {
                    node_capacity = node_capacity ? node_capacity * 2 : 8;
                    RegTryNode* grown = py_realloc(nodes, sizeof(RegTryNode) * (size_t)node_capacity);
                    if(grown == NULL) { ok = false; break; }
                    nodes = grown;
                }
                if(node_count == 1) nodes[0] = (RegTryNode){-1, 0, 0, 0};
                nodes[node_count] = (RegTryNode){h, (uint16_t)parent, (uint8_t)(i + 1),
                                                 (uint8_t)((state[i] & REG_HANDLER_HANDLING) ? 1 : 0)};
                node_of[key] = node_count++;
            } else if(nodes[node_of[key]].parent != parent) {
                ok = false;
                break;
            }
            parent = node_of[key];
        }
        at[pc] = (uint16_t)parent;
    }
    /* A compare-and-branch's second word belongs to it. */
    for(int pc = 0; ok && pc + 1 < length; pc++) {
        const RegOpcode op = RBC_OP(c11__getitem(RegBytecode, &code->code, pc));
        if((op == RBC_CMP_BRANCH || op == RBC_CMP_I8_BRANCH) && depth[pc] >= 0) {
            out[pc + 1] = out[pc];
            at[pc + 1] = at[pc];
        }
    }
#undef REACH
#undef STATE
    if(depth) py_free(depth);
    if(entries) py_free(entries);
    if(work) py_free(work);
    if(node_of) py_free(node_of);
    if(ok && nodes == NULL) { /* no try reached: the empty stack alone */
        nodes = py_malloc(sizeof(RegTryNode));
        if(nodes == NULL) ok = false;
        else nodes[0] = (RegTryNode){-1, 0, 0, 0};
    }
    if(!ok) {
        if(out) py_free(out);
        if(at) py_free(at);
        if(nodes) py_free(nodes);
        return;
    }
    code->handler_of = out;
    code->try_at = at;
    code->try_nodes = nodes;
}

#if TINYPY_ENABLE_HIR && TINYPY_HIR_GLOBAL_SSA
#if !TINYPY_HIR_OPTIMIZE
/* Only construct whole-body SSA when a pass can consume it. The separate
 * arena releases the graph before register allocation and runtime metadata. */
static uint8_t* hir_truth_plan(FrontendArena* arena, const PyHirCfg* cfg, uint8_t** live_blocks) {

    int n = cfg->source->source_words.length;
    bool candidate = false;
    for(int ip = 0; ip < n; ++ip) {
        Opcode op = (Opcode)PyHirSource__word(cfg->source, ip).op;
        if(cfg->depth[ip] == PY_HIR_DEPTH_UNKNOWN ||
           (op != OP_UNARY_NOT && op != OP_POP_JUMP_IF_TRUE && op != OP_POP_JUMP_IF_FALSE)) continue;
        if(ip > 0 && !cfg->leader[ip]) {
            /* These producers have no value facts yet. Most loop branches
             * and ordinary local truth tests need no SSA construction. */
            Opcode prev = (Opcode)PyHirSource__word(cfg->source, ip-1).op;
            if(is_binary_opcode(prev) || prev == OP_LOAD_FAST || prev == OP_LOAD_GLOBAL ||
               prev == OP_LOAD_NAME || prev == OP_LOAD_NONLOCAL || prev == OP_LOAD_ATTR ||
               prev == OP_LOAD_SELF_ATTR || prev == OP_LOAD_SUBSCR || prev == OP_CALL ||
               prev == OP_CALL_VARGS) continue;
        }
        candidate = true;
        break;
    }
    if(!candidate || PyHirSsa__has_opaque_control(cfg)) return NULL;
    FrontendArena scratch = {0};
    PyHirSsa ssa;
    uint8_t* plan = NULL;
    if(PyHirSsa__build(&ssa, &scratch, cfg)) {
        bool branches = false;
        for(int ip = 0; ip < n; ++ip) {
            if(ssa.ops[ip].folded_truth == PY_HIR_TRUTH_UNKNOWN) continue;
            if(!plan) {
                plan = FrontendArena__calloc(arena, (size_t)n, 1);
                if(!plan) break;
            }
            plan[ip] = ssa.ops[ip].folded_truth;
            branches |= PyHirSource__word(cfg->source, ip).op == OP_POP_JUMP_IF_TRUE || PyHirSource__word(cfg->source, ip).op == OP_POP_JUMP_IF_FALSE;
        }
        if(branches) {
            int32_t* work = FrontendArena__alloc(&scratch, (size_t)cfg->block_count * sizeof(*work));
            if(work) {
                *live_blocks = FrontendArena__alloc(arena, (size_t)cfg->block_count);
                if(*live_blocks) PyHirSsa__reachable(&ssa, *live_blocks, work);
            }
        }
    }
    FrontendArena__destroy(&scratch);
    return plan;
}

static bool hir_fold_truth(RegBuilder* b, const Bytecode* bc, bool truth, bool skip_literal) {
    uint16_t src = UINT16_MAX;
    if(!skip_literal && !vpop(b, &src)) return false;
    if(bc->op == OP_UNARY_NOT) {
        uint16_t dst;
        if(!result_reg(b, src, UINT16_MAX, &dst)) return false;
        return emit_def(b, RBC_ABC(RBC_LOAD_BOOL, dst, truth, 0), dst, true) && vpush(b, dst);
    }
    /* Preserve an executable source anchor even on the fallthrough edge.
     * Retain canonical copies required by the original CFG. */
    bool take = truth == (bc->op == OP_POP_JUMP_IF_TRUE);
    if(!materialize_stack(b)) return false;
    return emit_patch(b, RBC_ASBX(RBC_JUMP, 0, 0),
                      b->source_ip + (take ? (int16_t)bc->arg : 1));
}

static bool hir_scalar_literal(Opcode op) {
    return op == OP_LOAD_CONST || op == OP_LOAD_SMALL_INT || op == OP_LOAD_NONE ||
           op == OP_LOAD_TRUE || op == OP_LOAD_FALSE;
}
#else
static const PyHirRewrite* hir_opt_plan(FrontendArena* arena, const PyHirCfg* cfg,
                                      uint8_t** live_blocks, uint8_t** live_params,
                                      uint8_t* virtual_width, PyHirHoist* hoist, bool allow_extra,
                                      FrontendArena* scratch, PyHirSsa* graph) {
    if((uint32_t)cfg->source->source_words.length>PY_HIR_OPT_MAX_OPS ||
       (uint32_t)cfg->max_stack>PY_HIR_OPT_MAX_STACK || !PyHirOpt__candidate(cfg) ||
       (PyHirSsa__has_opaque_control(cfg) && (!TINYPY_HIR_SPECIAL_SCCP || !TINYPY_HIR_DIRECT_LOWER || !allow_extra))) return NULL;
    const PyHirRewrite* result = NULL;
    PyHirSsa ssa;
    bool built = false;
    if(graph->cfg) {
        ssa = *graph;
        built = PyHirSsa__analyze_lean(&ssa, scratch);
    } else built = PyHirSsa__build_lean(&ssa, scratch, cfg);
    if(built) {
        *graph=ssa;
        size_t n = (size_t)cfg->source->source_words.length;
        size_t nb = (size_t)cfg->block_count;
        PyHirRewrite* tmp = FrontendArena__alloc(scratch, n*sizeof(*tmp));
        uint8_t* live = FrontendArena__alloc(scratch, nb);
        uint32_t np = PyHirOpt__parameter_count(cfg);
        uint8_t* params = FrontendArena__alloc(scratch, np ? np : 1);
        /* Pass outputs live in the graph arena, but their work tables do not.
         * Reuse the same scratch arena across independent passes. */
        FrontendArena pass = {.minimum_capacity = 1024};
        if(tmp && live && params && PyHirOpt__plan(&ssa, &pass, tmp, live, params)) {
            FrontendArena__destroy(&pass);
            uint8_t width = 0;
            PyHirBanks banks = {0};
#if TINYPY_HIR_GLOBAL_EA
            /* Avoid increasing register pressure near the encoding limit.
             * The emitter can additionally retry without EA on failure. */
            if(allow_extra && (uint32_t)cfg->source->nlocals + (uint32_t)cfg->max_stack + PY_HIR_EA_MAX_WIDTH + 16u < REG_MAX_REGISTERS) {
                if(ssa.traced) banks.ops = FrontendArena__calloc(scratch, n, 1);
                width = PyHirEa__plan(&ssa,&pass,tmp,params,&banks);
            }
#else
            (void)allow_extra;
#endif
            PyHirHoist candidate = {0};
            if(allow_extra) {
                FrontendArena__destroy(&pass);
                PyHirGvn__plan(&ssa,&pass,tmp,live,params);
                if(!width && (uint32_t)cfg->source->nlocals + (uint32_t)cfg->max_stack + 16u + PY_HIR_HOIST_MAX <
                                 REG_MAX_REGISTERS) {
                    FrontendArena__destroy(&pass);
                    (void)PyHirLicm__plan(&ssa,&pass,tmp,live,&candidate);
                }
            }
            bool changed = banks.state;
            for(size_t ip=0; ip<n; ++ip) changed |= tmp[ip].kind != PY_HIR_KEEP;
            if(changed) {
                PyHirRewrite* plan = FrontendArena__alloc(arena, n*sizeof(*plan));
                uint8_t* keep = FrontendArena__alloc(arena, nb);
                uint8_t* keep_params = np ? FrontendArena__alloc(arena, np) : NULL;
                uint8_t* bank_ops = banks.count ? FrontendArena__alloc(arena, n) : NULL;
                if(!banks.count) banks.ops = NULL;
                if(plan && keep && (!np || keep_params) && (!banks.count || bank_ops)) {
                    memcpy(plan, tmp, n*sizeof(*plan));
                    memcpy(keep, live, nb);
                    if(np) memcpy(keep_params, params, np);
                    result = plan;
                    *live_blocks = keep;
                    *live_params = keep_params;
                    *virtual_width = width;
                    *hoist = candidate;
                    if(banks.count || banks.state) {
                        if(banks.count) memcpy(bank_ops, banks.ops, n);
                        hoist->banks = banks;
                        hoist->banks.ops = bank_ops;
                    }
                    if(ssa.traced && (hoist->quiet = FrontendArena__calloc(arena, n, 1)) != NULL)
                        for(int32_t k = 0; k < cfg->block_count; ++k)
                            if(!ssa.traced[k])
                                memset(hoist->quiet + cfg->blocks[k].start, 1,
                                       (size_t)(cfg->blocks[k].end - cfg->blocks[k].start));
                }
            }
        }
        FrontendArena__destroy(&pass);
    }
    return result;
}

#if !TINYPY_HIR_REQUIRE_DIRECT
static bool hir_apply_rewrite(RegBuilder* b, const Bytecode* bc, PyHirRewrite r) {
    if(r.kind == PY_HIR_REUSE_VALUE) {
        /* The compatibility emitter uses the source cursor index; the SSA
         * emitter uses the definition ID without reconstructing the cursor. */
        PyHirFlow flow;
        if(!PyHirCfg__flow_at(b->co,b->source_ip,&flow) || flow.required_depth > b->vdepth ||
           r.legacy_index >= b->vdepth-flow.required_depth) return false;
        uint16_t source=b->vstack[r.legacy_index];
        if(source==HIR_DEAD_REG) return false;
        b->vdepth-=flow.required_depth;
        b->last_def_retargetable=false;
        return vpush(b,source);
    }
    if(r.kind == PY_HIR_REUSE_HOIST) {
        if(r.immediate < 0 || b->hoist_reg + (unsigned)r.immediate >= b->alloc_base) return false;
        b->last_def_retargetable=false;
        return vpush(b,(uint16_t)(b->hoist_reg + (unsigned)r.immediate));
    }
    if(r.kind == PY_HIR_VIRTUAL_BUILD) {
        unsigned width = r.inputs;
        if(width < 1 || width > PY_HIR_EA_MAX_WIDTH || b->vdepth < (int32_t)width ||
           b->virtual_base + width > b->temp_base) return false;
        /* These slots double as regular temporaries when no virtual is live.
         * Preserve outside aliases, then perform a parallel copy so a source
         * in another scalar slot cannot be overwritten before it is read. */
        int32_t start = b->vdepth-(int32_t)width;
        for(unsigned i=0; i<width; ++i) temp_mark_busy(b,b->virtual_base+i);
        for(unsigned i=0; i<width; ++i) {
            uint16_t reg = (uint16_t)(b->virtual_base+i);
            for(int32_t j=0; j<start; ++j) {
                if(b->vstack[j] == reg) {
                    if(!snapshot_stack_aliases(b,reg)) return false;
                    break;
                }
            }
        }
        uint16_t src[PY_HIR_EA_MAX_WIDTH];
        uint8_t pending[PY_HIR_EA_MAX_WIDTH];
        unsigned remaining = 0;
        for(unsigned i=0; i<width; ++i) {
            src[i] = b->vstack[start+i];
            if(src[i] == HIR_DEAD_REG) return false;
            pending[i] = src[i] != b->virtual_base+i;
            remaining += pending[i];
        }
        int32_t first = b->out->code.length;
        while(remaining) {
            bool progress = false;
            for(unsigned i=0; i<width; ++i) {
                if(!pending[i]) continue;
                uint16_t dst = (uint16_t)(b->virtual_base+i);
                bool busy = false;
                for(unsigned j=0; j<width; ++j)
                    if(pending[j] && src[j] == dst) { busy = true; break; }
                if(busy) continue;
                if(!emit_move(b,dst,src[i])) return false;
                pending[i] = 0; --remaining; progress = true;
            }
            if(progress) continue;
            unsigned i=0;
            while(i<width && !pending[i]) ++i;
            uint16_t dst = (uint16_t)(b->virtual_base+i), tmp;
            if(!alloc_temp(b,&tmp) || !emit_move(b,tmp,dst)) return false;
            for(unsigned j=0; j<width; ++j) if(pending[j] && src[j] == dst) src[j] = tmp;
        }
        /* An all-in-place construction still owns a trace source location. */
        if(first == b->out->code.length && !emit_raw(b,RBC_ABC(RBC_MOVE,b->virtual_base,b->virtual_base,0))) return false;
        b->vdepth = start;
        b->last_def_retargetable = false;
        return vpush(b,HIR_DEAD_REG);
    }
    if(r.kind == PY_HIR_VIRTUAL_UNPACK) {
        unsigned width = r.inputs;
        uint16_t placeholder;
        if(width < 1 || width > PY_HIR_EA_MAX_WIDTH || b->virtual_base+width > b->temp_base ||
           !vpop(b,&placeholder) || placeholder != HIR_DEAD_REG) return false;
        b->last_def_retargetable = false;
        for(unsigned i=width; i>0; --i)
            if(!vpush(b,(uint16_t)(b->virtual_base+i-1))) return false;
        return true;
    }
    if(r.kind == PY_HIR_FOLD_BRANCH) {
        bool take = (r.immediate != 0) ==
                    (bc->op == OP_POP_JUMP_IF_TRUE || bc->op == OP_JUMP_IF_TRUE_OR_POP);
        bool keep = take && (bc->op == OP_JUMP_IF_TRUE_OR_POP || bc->op == OP_JUMP_IF_FALSE_OR_POP);
        uint16_t ignored;
        if(!keep && !vpop(b, &ignored)) return false;
        if(!materialize_stack(b) || !emit_patch(b, RBC_ASBX(RBC_JUMP, 0, 0),
                              b->source_ip + (take ? (int16_t)bc->arg : 1))) return false;
        /* Continue with the fallthrough stack shape, even if it is dead. */
        return !keep || vpop(b, &ignored);
    }
    if(r.kind>PY_HIR_REUSE_HOIST || r.inputs > 2 || b->vdepth < r.inputs) return false;
    uint16_t x = HIR_DEAD_REG, y = HIR_DEAD_REG;
    if(r.inputs && !vpop(b,&x)) return false;
    if(r.inputs == 2 && !vpop(b,&y)) return false;
    if(r.kind == PY_HIR_DROP_VALUE || r.kind == PY_HIR_DROP_STORE) {
        b->last_def_retargetable = false;
        return r.kind == PY_HIR_DROP_STORE || vpush(b, HIR_DEAD_REG);
    }
    uint16_t dst;
    if(!result_reg(b,x,y,&dst)) return false;
    if(r.kind == PY_HIR_FOLD_LOCAL_BOOL && x >= (uint16_t)b->co->nlocals) return false;
    /* The C byte is zero for ordinary booleans. A nonzero value is the
     * source local + 1, needed only by the trace/watchdog slow path. */
    RegBytecode inst = r.kind == PY_HIR_FOLD_I16 ? RBC_ASBX(RBC_LOAD_I16,dst,r.immediate)
                       : RBC_ABC(RBC_LOAD_BOOL,dst,r.immediate != 0,
                                 r.kind == PY_HIR_FOLD_LOCAL_BOOL ? x+1u : 0u);
    return emit_def(b,inst,dst,true) && vpush(b,dst);
}

static bool hir_has_dead(const RegBuilder* b) {
    for(int32_t i=0; i<b->vdepth; ++i) if(b->vstack[i] == HIR_DEAD_REG) return true;
    return false;
}

static bool hir_check_inputs(RegBuilder* b, const Bytecode* bc) {
    switch((Opcode)bc->op) {
        case OP_POP_TOP: case OP_DUP_TOP: case OP_DUP_TOP_TWO:
        case OP_ROT_TWO: case OP_ROT_THREE: return true;
        default: break;
    }
    PyHirFlow flow;
    if(!PyHirCfg__flow(b->co,bc,b->source_ip,&flow) || flow.required_depth > b->vdepth) return false;
    for(int32_t i=b->vdepth-flow.required_depth; i<b->vdepth; ++i) {
        if(b->vstack[i] == HIR_DEAD_REG) {
            set_error(b->error, REG_LOWER_INVALID_BYTECODE, b->source_ip, "live instruction consumes a dead HIR value");
            return false;
        }
    }
    return true;
}
#endif /* compatibility rewrite emitter */
#endif

#endif

#if TINYPY_ENABLE_HIR && TINYPY_HIR_GLOBAL_SSA && TINYPY_HIR_OPTIMIZE && TINYPY_HIR_DIRECT_LOWER
#include "hir_direct.inc"
#endif

static bool lower_impl(RegCode* out,
                       FrontendArena* arena,
                       const CodeObject* co,
                       uint64_t entry_bound,
                       RegLowerError* error, bool allow_extra, const PyHirParser* seed, bool* used_seed) {
    (void)allow_extra;
    (void)seed; (void)used_seed;
    if(used_seed) *used_seed = false;
    if(error) {
        error->status = REG_LOWER_OK;
        error->bytecode_ip = -1;
        error->message[0] = '\0';
    }
    if(out == NULL || co == NULL) {
        set_error(error, REG_LOWER_INVALID_BYTECODE, -1, "null RegCode or CodeObject");
        return false;
    }
    if(co->nlocals < 0 || co->nlocals > 255) {
        set_error(error,
                  REG_LOWER_TOO_MANY_REGISTERS,
                  -1,
                  "CodeObject has %d locals; register VM supports at most 255",
                  co->nlocals);
        return false;
    }

    PyHirCfg analysis = {0};
    PyHirCfgError cfg_error;
    bool cfg_ok = seed && allow_extra ?
        PyHirCfg__build_source(&analysis, arena, co, entry_bound,
                              seed->ops.data, seed->ops.length, &cfg_error) :
        PyHirCfg__build(&analysis, arena, co, entry_bound, &cfg_error);
    if(!cfg_ok) {
        RegLowerStatus status = REG_LOWER_INVALID_BYTECODE;
        switch(cfg_error.status) {
            case PY_HIR_CFG_UNSUPPORTED: status = REG_LOWER_UNSUPPORTED; break;
            case PY_HIR_CFG_STACK_MISMATCH: status = REG_LOWER_STACK_MISMATCH; break;
            case PY_HIR_CFG_OOM: status = REG_LOWER_OOM; break;
            default: break;
        }
        set_error(error, status, cfg_error.ip, "%s", cfg_error.message);
        return false;
    }
    const bool initial_no_jit=out->no_jit;
    (void)initial_no_jit;
    out->has_handlers = analysis.has_handlers;
    out->suspendable = false;
    const bool legacy_exhausted=(uint32_t)co->nlocals+(uint32_t)analysis.max_stack>=REG_MAX_REGISTERS;
    bool may_direct_rescue=false;
#if TINYPY_ENABLE_HIR && TINYPY_HIR_GLOBAL_SSA && TINYPY_HIR_OPTIMIZE && TINYPY_HIR_DIRECT_LOWER && TINYPY_HIR_COMPACT_FRAMES
    /* The old operand-stack bound is not a physical-register bound for SSA.
     * Only the canonical edge slots and actual live values need registers. */
    may_direct_rescue=(uint32_t)analysis.max_stack<=PY_HIR_STRUCT_MAX_CURSOR &&
        (uint32_t)co->nlocals+(uint32_t)analysis.max_canonical_stack<REG_MAX_REGISTERS;
#endif
    if(legacy_exhausted && !may_direct_rescue) {
        set_error(error,
                  REG_LOWER_TOO_MANY_REGISTERS,
                  -1,
                  "locals (%d) + operand stack (%d) exhaust 8-bit register space",
                  co->nlocals,
                  analysis.max_stack);
        return false;
    }

    c11_vector__clear(&out->code);
    c11_vector__clear(&out->source_ip);
    c11_vector__clear(&out->runtime_sites);
    c11_vector__clear(&out->inline_caches);
    /* About one instruction per source operation: grow once, trim at the end. */
    c11_vector__reserve(&out->code, co->source_words.length + 8);
    c11_vector__reserve(&out->source_ip, co->source_words.length + 8);
    out->quickened_count = 0;
    out->superinstruction_count = 0;
    out->nregs = 0;
    out->max_stack = (uint16_t)analysis.max_stack;
    out->max_call_window = 0;
    if(out->inplace_calls) py_free(out->inplace_calls);
    out->inplace_calls = NULL;
    if(out->fusion) py_free(out->fusion);
    out->fusion = NULL;
    out->trivial_return = 0;
    if(out->trace_stores) py_free(out->trace_stores);
    out->trace_stores = NULL;
    if(out->frame_state) py_free(out->frame_state);
    out->frame_state = NULL;

    const int32_t n = co->source_words.length;
    int32_t* source_to_reg = FrontendArena__alloc(arena, (size_t)(n + 1) * sizeof(int32_t));
    if(source_to_reg == NULL) {
        set_error(error, REG_LOWER_OOM, -1, "out of memory during register lowering");
        return false;
    }
    for(int32_t i = 0; i <= n; i++) source_to_reg[i] = -1;

    RegBuilder b;
    memset(&b, 0, sizeof(b));
    b.arena = arena;
    b.out = out;
    b.co = co;
    b.error = error;
    b.analysis = analysis;
    b.source_to_reg = source_to_reg;
    c11_vector__ctor(&b.patches, sizeof(RegPatch));
    b.stack_base = (uint16_t)co->nlocals;
#if TINYPY_ENABLE_HIR && TINYPY_HIR_COMPACT_FRAMES
    b.temp_base = (uint16_t)(co->nlocals + analysis.max_canonical_stack);
#else
    b.temp_base = (uint16_t)(co->nlocals + analysis.max_stack);
#endif
    b.alloc_base = b.temp_base;
    b.max_reg_plus_one = b.temp_base;
    b.last_def_code_index = -1;
    b.stored_global_ip = -2;
    out->temp_base = b.temp_base;
    out->nlocals = (uint16_t)co->nlocals;


    bool ok = true;
#if TINYPY_ENABLE_HIR && TINYPY_HIR_GLOBAL_SSA
    uint8_t* live_blocks = NULL;
#if TINYPY_HIR_OPTIMIZE
    uint8_t* live_params = NULL;
#if !TINYPY_HIR_REQUIRE_DIRECT
    uint32_t param_offset = 0;
#endif
    uint8_t virtual_width = 0;
    PyHirHoist hoist = {0};
    FrontendArena graph_arena={0};
    PyHirSsa graph={0};
    const bool parser_graph = seed && allow_extra &&
        (PyHirLinear__finish(&seed->linear, &graph, &graph_arena, &analysis) ||
         PyHirSsa__build_source(&graph, &graph_arena, &analysis,
                               seed->ops.data, seed->ops.length));
    const PyHirRewrite* opt_plan = NULL;
    if(allow_extra || !TINYPY_HIR_DIRECT_LOWER)
        opt_plan = hir_opt_plan(arena, &analysis, &live_blocks, &live_params,
                                &virtual_width, &hoist, allow_extra,&graph_arena,&graph);
    if(hoist.banks.state) {
        /* Frame state registers (PyHirBanks): below the allocator's base. */
        hoist.banks.state_base = b.temp_base;
        b.temp_base = (uint16_t)(b.temp_base + 1u + hoist.banks.count);
        b.alloc_base = b.temp_base;
    }
    if(hoist.count) {
        /* LICM's pinned literals (PyHirHoist): below the allocator's base,
         * loaded by the prologue. */
        b.hoist_reg = b.temp_base;
        b.temp_base = (uint16_t)(b.temp_base + hoist.count);
        b.alloc_base = b.temp_base;
    } else b.hoist_reg=HIR_DEAD_REG;
    b.virtual_base = b.temp_base;
    b.temp_base = (uint16_t)(b.temp_base + virtual_width);
    b.max_reg_plus_one = b.temp_base;
    out->temp_base = b.temp_base;
#else
    const uint8_t* truth_plan = hir_truth_plan(arena, &analysis, &live_blocks);
#endif
#endif

    /* Consume global scalar, EA, GVN and LICM plans in SSA form. */
#if TINYPY_ENABLE_HIR && TINYPY_HIR_GLOBAL_SSA && TINYPY_HIR_OPTIMIZE && TINYPY_HIR_DIRECT_LOWER
    const bool direct_eligible = direct_candidate(&b.analysis,opt_plan);
    bool direct_lowered = try_direct_lower(&b,opt_plan,live_blocks,live_params,&graph,&hoist,allow_extra,direct_eligible);
    if(direct_lowered && hoist.banks.state) {
        /* Where RegVM__force_frame finds the virtual bindings of a frame. */
        RegFrameState* state = py_malloc(sizeof(*state));
        if(state == NULL) c11__abort("out of memory");
        {
            memset(state, 0, sizeof(*state));
            state->inspected = (uint8_t)hoist.banks.state_base;
            state->count = hoist.banks.count;
            for(unsigned j = 0; j < hoist.banks.count; ++j) {
                state->banks[j].slot = hoist.banks.slot[j];
                state->banks[j].bank = (uint8_t)b.virtual_base;
                state->banks[j].width = hoist.banks.width[j];
                state->banks[j].list = hoist.banks.list[j];
                state->banks[j].cls = hoist.banks.cls[j];
                state->banks[j].outer = hoist.banks.outer[j];
                state->banks[j].shape = hoist.banks.shape[j];
                state->banks[j].flag = ((hoist.banks.flagged >> j) & 1u) ? (uint8_t)(hoist.banks.state_base + 1u + j) : 0;
            }
            out->frame_state = state;
        }
    }
#else
    bool direct_lowered = false;
#endif
#if TINYPY_ENABLE_HIR && TINYPY_HIR_GLOBAL_SSA && TINYPY_HIR_OPTIMIZE
    if(used_seed) *used_seed = parser_graph && direct_lowered;
    FrontendArena__destroy(&graph_arena);
#endif

#if TINYPY_ENABLE_HIR && TINYPY_HIR_GLOBAL_SSA && TINYPY_HIR_OPTIMIZE && TINYPY_HIR_DIRECT_LOWER
    /* An optional transformation must not force a return to the legacy
     * operand-stack allocator. Retry structural SSA without a rewrite plan. */
    if(!direct_lowered && direct_eligible && allow_extra && opt_plan) {
        /* All graph-owned data and this attempt's branch patches are dead. */
        FrontendArena__destroy(arena);
        return lower_impl(out,arena,co,entry_bound,error,false,NULL,used_seed);
    }
#endif
    if(legacy_exhausted && !direct_lowered) {
        set_error(error,REG_LOWER_TOO_MANY_REGISTERS,-1,
                  "locals (%d) + operand stack (%d) exhaust 8-bit register space",
                  co->nlocals,analysis.max_stack);
        return false;
    }

#if TINYPY_HIR_REQUIRE_DIRECT
    if(!direct_lowered) {
        set_error(error,REG_LOWER_UNSUPPORTED,-1,
                  "direct HIR lowering unavailable (source/SSA budget, control or register pressure)");
        return false;
    }
#else
    if(!direct_lowered) {
#if TINYPY_HIR_DIRECT_DIAGNOSTICS
        fprintf(stderr,"[TinyPy HIR compatibility] %s: %d operations\n",co->name?co->name->data:"?",n);
#endif
        b.vstack=FrontendArena__alloc(arena,(size_t)(analysis.max_stack+2)*sizeof(*b.vstack));
        if(!b.vstack) {
            set_error(error,REG_LOWER_OOM,-1,"out of memory during compatibility lowering");
            return false;
        }
    }

    /* The whole-body HIR CFG is the source of control-flow truth. Each block
     * starts with canonical incoming parameters, and only fallthrough edges
     * need the final parallel copy here (taken edges do it in the emitter). */
    for(int32_t id = 0; !direct_lowered && ok && id < analysis.block_count; ++id) {
        const PyHirBlock* block = &analysis.blocks[id];
#if TINYPY_ENABLE_HIR && TINYPY_HIR_GLOBAL_SSA && TINYPY_HIR_OPTIMIZE
        const uint8_t* incoming_live = live_params ? live_params + param_offset : NULL;
        param_offset += (uint32_t)block->parameter_count;
#endif
#if TINYPY_ENABLE_HIR && TINYPY_HIR_GLOBAL_SSA
        if(live_blocks && !live_blocks[id]) continue;
#endif
        if(block->start == n) continue;
        b.vdepth = block->parameter_count;
        b.last_def_retargetable = false;
        for(int32_t i = 0; i < b.vdepth; ++i) {
#if TINYPY_ENABLE_HIR && TINYPY_HIR_GLOBAL_SSA && TINYPY_HIR_OPTIMIZE
            if(incoming_live && !incoming_live[i]) b.vstack[i] = HIR_DEAD_REG;
            else
#endif
            b.vstack[i] = (uint16_t)(b.stack_base + i);
        }

#if TINYPY_ENABLE_HIR && TINYPY_HIR_GLOBAL_SSA && TINYPY_HIR_OPTIMIZE
        int32_t next_rewrite = block->start;
#endif
        for(int32_t ip = block->start; ip < block->end; ++ip) {
            b.source_ip = ip;
            b.source_to_reg[ip] = b.out->code.length;
            reset_temps(&b);

#if TINYPY_ENABLE_HIR && TINYPY_HIR_GLOBAL_SSA
#if TINYPY_HIR_OPTIMIZE
            if(ip == 0 && hoist.count) {
                /* The prologue: LICM's literals into their pinned registers
                 * (PyHirLicm__plan proved no edge returns to the entry). */
                b.source_ip=-1;
                for(unsigned j=0; ok && j<hoist.count; ++j)
                    ok=emit_def(&b,hir_literal_word(PyHirSource__header(co, hoist.literal_ip[j]),
                                                    (uint16_t)(b.hoist_reg+j)),(uint16_t)(b.hoist_reg+j),false);
                if(!ok) break;
                b.source_ip=ip;
            }
            if(opt_plan && opt_plan[ip].kind != PY_HIR_KEEP) {
                if(!hir_apply_rewrite(&b, PY_HIR_WORD_PTR(co, ip), opt_plan[ip])) { ok = false; break; }
                continue;
            }
#else
            if(truth_plan) {
                /* Remove a single-use adjacent literal only on the same
                 * source line and within the same basic block. */
                if(ip + 1 < block->end && truth_plan[ip+1] && hir_scalar_literal((Opcode)PyHirSource__word(co, ip).op) &&
                   co->source_words.length > ip+1) {

                    if(PyHirSource__same_location(co, ip, ip+1)) {
                        b.source_ip = ++ip;
                        b.source_to_reg[ip] = b.out->code.length;
                        if(!hir_fold_truth(&b, PY_HIR_WORD_PTR(co, ip), truth_plan[ip] == PY_HIR_TRUTH_TRUE, true)) {
                            ok = false;
                            break;
                        }
                        continue;
                    }
                }
                if(truth_plan[ip]) {
                    if(!hir_fold_truth(&b, PY_HIR_WORD_PTR(co, ip), truth_plan[ip] == PY_HIR_TRUTH_TRUE, false)) {
                        ok = false;
                        break;
                    }
                    continue;
                }
            }
#endif
#endif
#if TINYPY_ENABLE_HIR
            int32_t region_end = block->end;
            bool can_region = true;
#if TINYPY_HIR_GLOBAL_SSA && TINYPY_HIR_OPTIMIZE
            if(opt_plan) {
                /* A regional rewrite must not eat another planned operation
                 * or try to allocate a register for an abstract dead slot. */
                if(next_rewrite <= ip) {
                    next_rewrite = ip + 1;
                    while(next_rewrite < block->end && opt_plan[next_rewrite].kind == PY_HIR_KEEP) ++next_rewrite;
                }
                region_end = next_rewrite;
                if(hir_has_dead(&b)) {
                    can_region = false;
                    if(!hir_check_inputs(&b, PY_HIR_WORD_PTR(co, ip))) { ok = false; break; }
                }
            }
#endif
            const int32_t consumed = can_region ? try_lower_hir_region(&b, ip, region_end) : 0;
            if(consumed < 0) {
                ok = false;
                break;
            }
            if(consumed > 0) {
                ip += consumed - 1;
                continue;
            }
#endif
            if(!lower_instruction(&b, PY_HIR_WORD_PTR(co, ip))) {
                if(error && error->status == REG_LOWER_OK) {
                    set_error(error, REG_LOWER_INVALID_BYTECODE, ip,
                              "failed to lower opcode %u", (unsigned)PyHirSource__word(co, ip).op);
                }
                ok = false;
                break;
            }
        }
        if(ok && block->successor_count != 0 &&
           block->successors[0].kind == PY_HIR_EDGE_FALLTHROUGH &&
           analysis.leader[block->end] && !materialize_stack(&b)) ok = false;
    }

#endif /* compatibility emitter */

    if(ok) {
        b.source_to_reg[n] = b.out->code.length;
        c11__foreach(RegPatch, &b.patches, patch) {
            if(patch->target_ip < 0 || patch->target_ip > n ||
               b.source_to_reg[patch->target_ip] < 0) {
                set_error(error,
                          REG_LOWER_INVALID_BYTECODE,
                          -1,
                          "register jump targets unreachable HIR source operation %d",
                          patch->target_ip);
                ok = false;
                break;
            }
            int32_t offset = b.source_to_reg[patch->target_ip] - (int32_t)patch->code_index;
            if(offset < INT16_MIN || offset > INT16_MAX) {
                set_error(error,
                          REG_LOWER_JUMP_TOO_FAR,
                          patch->target_ip,
                          "register-bytecode jump offset %d does not fit int16",
                          offset);
                ok = false;
                break;
            }
            RegBytecode* inst = c11__at(RegBytecode, &b.out->code, patch->code_index);
            *inst = (*inst & 0x0000FFFFu) | ((uint32_t)(uint16_t)(int16_t)offset << 16);
        }
    }

#if TINYPY_ENABLE_HIR && TINYPY_HIR_GLOBAL_SSA && TINYPY_HIR_OPTIMIZE
    /* Attach replay records to a real instruction in the same basic block.
     * An external incoming edge must never bypass the original store but
     * enter its replay. If an optional rewrite erased the anchor, retry the
     * entire lowering without optional transformations. */
    if(ok && opt_plan) {
        uint32_t count=0;
        for(int32_t ip=0;ip<n;++ip)
            if(opt_plan[ip].kind==PY_HIR_DROP_STORE && b.source_to_reg[ip]>=0) ++count;
        if(count) {
            RegTraceStores* replay=py_malloc(sizeof(*replay)+(size_t)count*sizeof(RegTraceStore));
            if(!replay) ok=false;
            else {
                replay->count=0;
                for(int32_t k=0;k<analysis.block_count && ok;++k) {
                    const PyHirBlock* block=&analysis.blocks[k];
                    for(int32_t ip=block->start;ip<block->end;++ip) {
                        if(opt_plan[ip].kind!=PY_HIR_DROP_STORE || b.source_to_reg[ip]<0) continue;
                        int32_t pc=b.source_to_reg[ip];
                        if(ip<=block->start || b.source_to_reg[ip-1]!=pc || pc>=out->code.length) { ok=false; break; }
                        int32_t anchor=c11__getitem(int32_t,&out->source_ip,pc);
                        RegOpcode opcode=RBC_OP(c11__getitem(RegBytecode,&out->code,pc));
                        if(anchor<=ip || anchor>=block->end || opcode==RBC_NOP || opcode==RBC_SUPER_DATA ||
                           (replay->count && replay->entries[replay->count-1].pc>pc)) { ok=false; break; }
                        replay->entries[replay->count++]=(RegTraceStore){pc,ip-1};
                    }
                }
                if(ok && replay->count==count) out->trace_stores=replay;
                else { py_free(replay); ok=false; }
            }
        }
    }
    const bool hir_rewritten = opt_plan != NULL;
#else
    const bool hir_rewritten = false;
#endif
    if(ok) {
        out->nregs = b.max_reg_plus_one;
        if(out->nregs < (uint16_t)co->nlocals) out->nregs = (uint16_t)co->nlocals;
        /* Not compiled while it is prepared: a body with handlers may be once
         * prepared (below); suspendable code never is. */
        const bool base_no_jit = out->no_jit;
        out->no_jit = out->no_jit || out->has_handlers || out->suspendable;
        /* Source-to-register maps, CFG and rewrite plans are no longer
         * needed. Do not overlap their lifetime with register allocation. */
        uint8_t* quiet = NULL;
#if TINYPY_ENABLE_HIR && TINYPY_HIR_GLOBAL_SSA && TINYPY_HIR_OPTIMIZE
        if(direct_lowered && hoist.quiet && (quiet = py_malloc((size_t)co->source_words.length)) != NULL)
            memcpy(quiet, hoist.quiet, (size_t)co->source_words.length);
#endif
        FrontendArena__destroy(arena);
        ok = prepare_runtime(out, co, error, arena, hir_rewritten, true, quiet);
        if(quiet) py_free(quiet);
        /* A body with handlers is compiled when its try entries nest as blocks
         * (handler_of: the JIT's edges to them), in its final code. */
        if(out->handler_of) py_free(out->handler_of);
        if(out->try_at) py_free(out->try_at);
        if(out->try_nodes) py_free(out->try_nodes);
        out->handler_of = NULL;
        out->try_at = NULL;
        out->try_nodes = NULL;
        if(ok && !base_no_jit && (out->has_handlers || out->suspendable)) {
            bool jit = true;
            if(out->has_handlers) {
                reg_handler_table(out);
                jit = out->handler_of != NULL;
            }
            /* Suspendable code: when a loop of it never suspends (its back
             * edges then ask the JIT); one that does stays the interpreter's
             * (not even its back edges ask). */
            if(jit && out->suspendable) jit = reg_quiet_loop(out);
            out->no_jit = !jit;
        }
    }
    if(!ok) {
        c11_vector__clear(&out->code);
        c11_vector__clear(&out->source_ip);
        c11_vector__clear(&out->runtime_sites);
        c11_vector__clear(&out->inline_caches);
        out->nregs = 0;
        if(out->trace_stores) py_free(out->trace_stores);
        out->trace_stores=NULL;
    }

#if TINYPY_ENABLE_HIR && TINYPY_HIR_GLOBAL_SSA && TINYPY_HIR_OPTIMIZE
    if(!ok && (hir_rewritten || direct_lowered) && allow_extra) {
        out->no_jit=initial_no_jit;
        /* Optional EA/GVN/LICM may increase pressure or jump distances.
         * Retry with only the original global simplification plan. */
        FrontendArena__destroy(arena);
        return lower_impl(out,arena,co,entry_bound,error,false,NULL,used_seed);
    }
#endif
#if TINYPY_ENABLE_HIR && TINYPY_HIR_GLOBAL_SSA && TINYPY_HIR_OPTIMIZE && TINYPY_HIR_DIRECT_LOWER && TINYPY_HIR_DIRECT_DIAGNOSTICS
    if(ok && direct_lowered)
        fprintf(stderr,"[TinyPy HIR direct] %s: %d operations, %u registers\n",co->name?co->name->data:"?",co->source_words.length,(unsigned)out->nregs);
#endif
    return ok;
}


static RegOpcode immediate_variant(RegOpcode op) {
    switch(op) {
        case RBC_ADD: return RBC_ADD_I8;
        case RBC_SUB: return RBC_SUB_I8;
        case RBC_MUL: return RBC_MUL_I8;
        case RBC_CMP_LT: return RBC_CMP_LT_I8;
        case RBC_CMP_LE: return RBC_CMP_LE_I8;
        case RBC_CMP_EQ: return RBC_CMP_EQ_I8;
        case RBC_CMP_NE: return RBC_CMP_NE_I8;
        case RBC_CMP_GT: return RBC_CMP_GT_I8;
        case RBC_CMP_GE: return RBC_CMP_GE_I8;
        default: return RBC_NOP;
    }
}

static RegOpcode reverse_compare(RegOpcode op) {
    switch(op) {
        case RBC_CMP_LT: return RBC_CMP_GT;
        case RBC_CMP_LE: return RBC_CMP_GE;
        case RBC_CMP_EQ: return RBC_CMP_EQ;
        case RBC_CMP_NE: return RBC_CMP_NE;
        case RBC_CMP_GT: return RBC_CMP_LT;
        case RBC_CMP_GE: return RBC_CMP_LE;
        default: return RBC_NOP;
    }
}

static int compare_code(RegOpcode op) {
    switch(op) {
        case RBC_CMP_LT: return REG_CMP_LT;
        case RBC_CMP_LE: return REG_CMP_LE;
        case RBC_CMP_EQ: return REG_CMP_EQ;
        case RBC_CMP_NE: return REG_CMP_NE;
        case RBC_CMP_GT: return REG_CMP_GT;
        case RBC_CMP_GE: return REG_CMP_GE;
        default: return -1;
    }
}

static int immediate_compare_code(RegOpcode op) {
    switch(op) {
        case RBC_CMP_LT_I8: return REG_CMP_LT;
        case RBC_CMP_LE_I8: return REG_CMP_LE;
        case RBC_CMP_EQ_I8: return REG_CMP_EQ;
        case RBC_CMP_NE_I8: return REG_CMP_NE;
        case RBC_CMP_GT_I8: return REG_CMP_GT;
        case RBC_CMP_GE_I8: return REG_CMP_GE;
        default: return -1;
    }
}

static void mark_jump_targets(const RegCode* code, uint8_t* target) {
    memset(target, 0, (size_t)code->code.length);
    for(int32_t pc = 0; pc < code->code.length; pc++) {
        RegBytecode inst = c11__getitem(RegBytecode, &code->code, pc);
        RegOpcode op = RBC_OP(inst);
        int32_t dst = -1;
        switch(op) {
            case RBC_FOR_ITER:
            case RBC_FOR_GENERATOR:
            case RBC_FOR_ARRAY2D:
            case RBC_FOR_LIST:
            case RBC_FOR_TUPLE:
            case RBC_FOR_DICT:
            case RBC_FOR_DICT_UNPACK:
            case RBC_FOR_UNPACK:
            case RBC_FOR_RANGE:
            case RBC_FOR_STR:
            case RBC_JUMP:
            case RBC_JUMP_IF_FALSE:
            case RBC_JUMP_IF_TRUE:
            case RBC_JUMP_IF_TRUE_OR_POP:
            case RBC_JUMP_IF_FALSE_OR_POP:
            case RBC_SHORTCUT_IF_FALSE_OR_POP:
            case RBC_JUMP_IF_NOT_MATCH:
            case RBC_BEGIN_TRY: /* the handler entry */
            case RBC_END_ASYNC_FOR:
                dst = pc + RBC_SBX(inst);
                break;
            case RBC_CMP_BRANCH:
            case RBC_CMP_I8_BRANCH:
                if(pc + 1 < code->code.length) {
                    const RegBytecode ext = c11__getitem(RegBytecode, &code->code, pc + 1);
                    dst = pc + 1 + RBC_SBX(ext);
                }
                break;
            default: break;
        }
        if(dst >= 0 && dst < code->code.length) target[dst] = 1;
    }
    if(code->trace_stores) for(uint32_t i=0;i<code->trace_stores->count;++i)
        target[code->trace_stores->entries[i].pc]=1;
}

static bool is_reg_control_terminator(RegOpcode op) {
    switch(op) {
        case RBC_FOR_ITER:
        case RBC_FOR_GENERATOR:
        case RBC_FOR_ARRAY2D:
        case RBC_FOR_LIST:
        case RBC_FOR_TUPLE:
        case RBC_FOR_DICT:
        case RBC_FOR_DICT_UNPACK:
        case RBC_FOR_UNPACK:
        case RBC_FOR_RANGE:
        case RBC_FOR_STR:
        case RBC_JUMP:
        case RBC_JUMP_IF_FALSE:
        case RBC_JUMP_IF_TRUE:
        case RBC_JUMP_IF_TRUE_OR_POP:
        case RBC_JUMP_IF_FALSE_OR_POP:
        case RBC_SHORTCUT_IF_FALSE_OR_POP:
        case RBC_JUMP_IF_NOT_MATCH:
        case RBC_RETURN:
        case RBC_RETURN_NONE:
        case RBC_RAISE:
        case RBC_RE_RAISE:
        case RBC_END_ASYNC_FOR:
            return true;
        default:
            return false;
    }
}

/*
 * Temp registers are block-local and intentionally reused in later blocks.
 * Before deleting a small-int producer, make sure the produced temp is not
 * consumed again in the same block. The raw-field check is conservative: an
 * immediate byte equal to the temp number may suppress a fold, but can never
 * make an unsafe fold legal.
 */
/*
 * Opcodes that write A and otherwise only read registers B/C (or carry Bx /
 * an immediate). Writing the temporary there ends its previous value.
 */
static bool writes_a_only(RegOpcode op) {
    if(op >= RBC_ADD && op <= RBC_NOT_CONTAINS) return true;
    if(op >= RBC_ADD_INT && op <= RBC_CMP_GE_NUM) return true;
    if(op >= RBC_ADD_I8 && op <= RBC_CMP_GE_I8) return true;
    if(op == RBC_ADD_I8_COMMIT || op == RBC_SUB_I8_COMMIT || op == RBC_MUL_I8_COMMIT) return true;
    switch(op) {
        case RBC_MOVE:
        case RBC_LOAD_CONST:
        case RBC_LOAD_NONE:
        case RBC_LOAD_NIL:
        case RBC_LOAD_ELLIPSIS:
        case RBC_LOAD_BOOL:
        case RBC_LOAD_I16:
        case RBC_LOAD_NAME_INT:
        case RBC_LOAD_GLOBAL:
        case RBC_LOAD_GLOBAL_IC:
        case RBC_LOAD_GLOBAL_CALL_IC:
        case RBC_LOAD_NONLOCAL:
        case RBC_LOAD_NONLOCAL_IC:
        case RBC_LOAD_NONLOCAL_CALL_IC:
        case RBC_LOAD_FUNCTION:
        case RBC_LOAD_SUBSCR:
        case RBC_LOAD_SUBSCR_OP:
        case RBC_LOAD_SUBSCR_BRANCH:
        case RBC_LOAD_NAME:
        case RBC_LOAD_CLASS_GLOBAL:
        case RBC_IMPORT_PATH:
        case RBC_BUILD_BYTES:
        case RBC_NEG:
        case RBC_NOT:
        case RBC_INVERT:
        case RBC_POS:
        case RBC_GET_ITER: return true;
        default: return false;
    }
}

static bool is_relative_jump(RegOpcode op);

/*
 * ABx / AsBx encodings: B and C hold a pool index, a constant or a branch
 * offset, so only A (plus A + 1 for the two-register forms) names registers.
 */
static int bx_register_count(RegOpcode op) {
    if(is_relative_jump(op)) return 1;
    switch(op) {
        case RBC_LOAD_CONST:
        case RBC_LOAD_I16:
        case RBC_LOAD_NAME_INT:
        case RBC_LOAD_GLOBAL:
        case RBC_LOAD_GLOBAL_IC:
        case RBC_LOAD_GLOBAL_CALL_IC:
        case RBC_LOAD_NONLOCAL:
        case RBC_LOAD_NONLOCAL_IC:
        case RBC_LOAD_NONLOCAL_CALL_IC:
        case RBC_LOAD_FUNCTION:
        case RBC_LOAD_ATTR:
        case RBC_LOAD_ATTR_IC:
        case RBC_LOAD_ATTR_OP_IC:
        case RBC_LOAD_ATTR_BRANCH_IC:
        case RBC_STORE_GLOBAL:
        case RBC_DELETE_FAST:
        case RBC_DELETE_GLOBAL:
        case RBC_DELETE_ATTR:
        case RBC_BUILD_BYTES:
        case RBC_FORMAT_STRING:
        case RBC_LOAD_NAME:
        case RBC_STORE_NAME:
        case RBC_DELETE_NAME:
        case RBC_LOAD_CLASS_GLOBAL:
        case RBC_IMPORT_PATH:
        case RBC_BEGIN_CLASS:
        case RBC_END_CLASS:
        case RBC_STORE_CLASS_ATTR:
        case RBC_ADD_CLASS_ANNOTATION: return 1;
        case RBC_LOAD_METHOD:
        case RBC_LOAD_METHOD_IC:
        case RBC_LOAD_METHOD_CALL_IC:
        case RBC_STORE_ATTR:
        case RBC_STORE_ATTR_IC: return 2;
        default: return 0; /* ABC: A, B and C may all be registers */
    }
}

/* LOAD_ATTR/LOAD_METHOD/STORE_ATTR families: may carry a three-address object operand. */
static bool is_attr_access(RegOpcode op) {
    switch(op) {
        case RBC_LOAD_ATTR: case RBC_LOAD_ATTR_IC: case RBC_LOAD_ATTR_OP_IC: case RBC_LOAD_ATTR_BRANCH_IC:
        case RBC_LOAD_METHOD: case RBC_LOAD_METHOD_IC: case RBC_LOAD_METHOD_CALL_IC:
        case RBC_STORE_ATTR: case RBC_STORE_ATTR_IC: return true;
        default: return false;
    }
}

static bool is_store_attr(RegOpcode op) { return op == RBC_STORE_ATTR || op == RBC_STORE_ATTR_IC; }

/* Does `inst` name register `reg` at all (read or write)? Conservative for ABC forms. */
static bool names_register(RegBytecode inst, uint8_t reg) {
    const RegOpcode op = RBC_OP(inst);
    int bx_regs = bx_register_count(op);
    if(bx_regs == 0) return RBC_A(inst) == reg || RBC_B(inst) == reg || RBC_C(inst) == reg;
    if(is_attr_access(op) && RBC_ATTR_IS3(inst)) {
        /* Three-address form: the object register replaces A (or A + 1). */
        if(reg == RBC_ATTR_OBJECT(inst, 0)) return true;
        if(is_store_attr(op)) bx_regs = 1;
    }
    return reg >= RBC_A(inst) && reg < RBC_A(inst) + bx_regs;
}

static bool temp_has_later_block_use(const RegCode* code,
                                     const uint8_t* target,
                                     int32_t first_pc,
                                     uint8_t temp) {
    const RegBytecode* words = (const RegBytecode*)code->code.data;
    for(int32_t pc = first_pc; pc < code->code.length; pc++) {
        if(target[pc]) break;
        RegBytecode inst = words[pc];
        RegOpcode op = RBC_OP(inst);
        /* Temporaries are recycled within a block: a redefinition ends the search. */
        if(writes_a_only(op) && RBC_A(inst) == temp &&
           (bx_register_count(op) != 0 || (RBC_B(inst) != temp && RBC_C(inst) != temp)))
            return false;
        if(names_register(inst, temp)) return true;
        if(is_reg_control_terminator(op)) break;
    }
    return false;
}

static void optimize_superinstructions(RegCode* code, uint8_t* target) {
    if(code->code.length < 2) return;

    mark_jump_targets(code, target);

    RegBytecode* words = (RegBytecode*)code->code.data;

    /* Forward single-use temporary copies into their immediate consumer.
     * Work backwards to collapse MOVE chains. Locals remain materialized for
     * inspection, and neither branch targets nor helper calls are crossed.
     * Temp registers are block-local (the same rule as the immediate fold).
     */
    for(int32_t pc = code->code.length - 2; pc >= 0; pc--) {
        const RegBytecode move = words[pc];
        if(RBC_OP(move) != RBC_MOVE || RBC_A(move) < code->temp_base || RegCode__trace_store_at(code,pc)) continue;
        int32_t next = pc + 1;
        while(next < code->code.length && !target[next] && RBC_OP(words[next]) == RBC_NOP) next++;
        if(next >= code->code.length || target[next]) continue;
        const RegBytecode use = words[next];
        const RegOpcode op = RBC_OP(use);
        const bool binary = op >= RBC_ADD && op <= RBC_CMP_GE;
        if(!binary && op != RBC_MOVE) continue;
        const uint8_t tmp = RBC_A(move), src = RBC_B(move);
        uint8_t b = RBC_B(use), c = RBC_C(use);
        if(b != tmp && (!binary || c != tmp)) continue;
        /* A use that overwrites tmp itself ends its old value (it reads before writing). */
        if(RBC_A(use) != tmp && temp_has_later_block_use(code, target, next + 1, tmp)) continue;
        if(b == tmp) b = src;
        if(binary && c == tmp) c = src;
        words[next] = RBC_ABC(op, RBC_A(use), b, c);
        words[pc] = RBC_ABC(RBC_NOP, 0, 0, 0);
        code->superinstruction_count++;
    }

    /* Fold a temporary small-int load into the immediately consuming operation. */
    for(int32_t pc = 0; pc + 1 < code->code.length; pc++) {
        RegBytecode load = words[pc];
        if(RBC_OP(load) != RBC_LOAD_I16 || RegCode__trace_store_at(code,pc)) continue;
        int32_t imm = RBC_SBX(load);
        if(imm < INT8_MIN || imm > INT8_MAX) continue;

        uint8_t tmp = RBC_A(load);
        if(tmp < code->temp_base) continue;

        RegBytecode use = words[pc + 1];
        RegOpcode op = RBC_OP(use);
        RegOpcode folded = RBC_NOP;
        uint8_t other = 0;

        /* A duplicated operand still needs the temporary value after folding. */
        if(RBC_B(use) == tmp && RBC_C(use) == tmp) continue;
        if(target[pc + 1]) continue;

        if(RBC_C(use) == tmp) {
            folded = immediate_variant(op);
            other = RBC_B(use);
        } else if(RBC_B(use) == tmp) {
            if(op == RBC_ADD || op == RBC_MUL || op == RBC_CMP_EQ || op == RBC_CMP_NE) {
                folded = immediate_variant(op);
                other = RBC_C(use);
            } else {
                RegOpcode reversed = reverse_compare(op);
                if(reversed != RBC_NOP) {
                    folded = immediate_variant(reversed);
                    other = RBC_C(use);
                }
            }
        }

        if(folded == RBC_NOP) continue;
        if(RBC_A(use) != tmp && temp_has_later_block_use(code, target, pc + 2, tmp)) continue;
        words[pc] = RBC_ABC(RBC_NOP, 0, 0, 0);
        words[pc + 1] = RBC_ABC(folded, RBC_A(use), other, (uint8_t)(int8_t)imm);
        code->superinstruction_count++;
    }

    /*
     * Fuse compare + pop-branch without changing code size. A CFG boundary can
     * force the lowering pass to materialize the comparison result through one
     * MOVE; recognize that form too. The extension word stores both the branch
     * delta and how many trailing words the interpreter should skip.
     */
    for(int32_t pc = 0; pc + 1 < code->code.length; pc++) {
        RegBytecode cmp = words[pc];
        int cc = compare_code(RBC_OP(cmp));
        bool immediate = false;
        if(cc < 0) {
            cc = immediate_compare_code(RBC_OP(cmp));
            immediate = cc >= 0;
        }
        if(cc < 0) continue;
        if(RBC_A(cmp) < code->temp_base) continue;

        int32_t branch_pc = pc + 1;
        uint8_t skip_words = 0;
        uint8_t branch_reg = RBC_A(cmp);

        if(branch_pc < code->code.length && RBC_OP(words[branch_pc]) == RBC_MOVE &&
           RBC_B(words[branch_pc]) == RBC_A(cmp)) {
            if(branch_pc + 1 >= code->code.length || target[branch_pc]) continue;
            branch_reg = RBC_A(words[branch_pc]);
            branch_pc++;
            skip_words = 1;
        }

        RegBytecode branch = words[branch_pc];
        RegOpcode bop = RBC_OP(branch);
        if((bop != RBC_JUMP_IF_FALSE && bop != RBC_JUMP_IF_TRUE) ||
           RBC_A(branch) != branch_reg || target[branch_pc])
            continue;

        int32_t target_pc = branch_pc + RBC_SBX(branch);
        int32_t ext_offset = target_pc - (pc + 1);
        if(ext_offset < INT16_MIN || ext_offset > INT16_MAX) continue;

        uint8_t control = (uint8_t)cc;
        if(bop == RBC_JUMP_IF_TRUE) control |= REG_CMP_BRANCH_TRUE;
        if(immediate) {
            words[pc] = RBC_ABC(RBC_CMP_I8_BRANCH, RBC_B(cmp), RBC_C(cmp), control);
        } else {
            words[pc] = RBC_ABC(RBC_CMP_BRANCH, RBC_B(cmp), RBC_C(cmp), control);
        }
        words[pc + 1] = RBC_ASBX(RBC_SUPER_DATA, skip_words, (int16_t)ext_offset);
        if(skip_words) words[pc + 2] = RBC_ABC(RBC_NOP, 0, 0, 0);
        code->superinstruction_count++;
        pc += 1 + skip_words;
    }
}

/* Opcodes whose sBx is a branch offset relative to their own pc. */
static bool is_relative_jump(RegOpcode op) {
    switch(op) {
        case RBC_FOR_ITER:
        case RBC_FOR_GENERATOR:
        case RBC_FOR_ARRAY2D:
        case RBC_FOR_LIST:
        case RBC_FOR_TUPLE:
        case RBC_FOR_DICT:
        case RBC_FOR_DICT_UNPACK:
        case RBC_FOR_UNPACK:
        case RBC_FOR_RANGE:
        case RBC_FOR_STR:
        case RBC_JUMP:
        case RBC_JUMP_IF_FALSE:
        case RBC_JUMP_IF_TRUE:
        case RBC_JUMP_IF_TRUE_OR_POP:
        case RBC_JUMP_IF_FALSE_OR_POP:
        case RBC_SHORTCUT_IF_FALSE_OR_POP:
        case RBC_JUMP_IF_NOT_MATCH:
        case RBC_BEGIN_TRY:
        case RBC_END_ASYNC_FOR: return true;
        default: return false;
    }
}

/*
 * A conditional branch that falls through into an unconditional JUMP:
 *     if cond goto T; goto L      =>      if !cond goto L; goto T
 * A loop body ending in an `if` that leaves the loop (`if x % i == 0: return`)
 * then branches back to the loop header directly and the JUMP leaves the hot
 * path. Only the branch sense flips, never the comparison, so NaN operands
 * keep their behavior. A JUMP that is itself a branch target stays put.
 */
static void invert_branches_over_jumps(RegCode* code, uint8_t* target) {
    const int32_t n = code->code.length;
    if(n < 2) return;
    mark_jump_targets(code, target);
    RegBytecode* words = (RegBytecode*)code->code.data;
    for(int32_t pc = 0; pc + 1 < n; pc++) {
        const RegBytecode inst = words[pc];
        const RegOpcode op = RBC_OP(inst);
        const bool fused = op == RBC_CMP_BRANCH || op == RBC_CMP_I8_BRANCH;
        if(!fused && op != RBC_JUMP_IF_FALSE && op != RBC_JUMP_IF_TRUE) continue;
        /* The branch offset is relative to `base`: the payload word for fused branches. */
        const int32_t base = fused ? pc + 1 : pc;
        const RegBytecode encoded = words[base];
        const int32_t jpc = fused ? pc + 2 + RBC_A(encoded) : pc + 1;
        if(jpc >= n || target[jpc] || RBC_OP(words[jpc]) != RBC_JUMP) continue;
        const int32_t taken = base + RBC_SBX(encoded);
        const int32_t loop = jpc + RBC_SBX(words[jpc]);
        const int32_t to_loop = loop - base, to_taken = taken - jpc;
        if(to_loop < INT16_MIN || to_loop > INT16_MAX || to_taken < INT16_MIN || to_taken > INT16_MAX)
            continue;
        if(fused) {
            words[pc] = RBC_ABC(op, RBC_A(inst), RBC_B(inst), RBC_C(inst) ^ REG_CMP_BRANCH_TRUE);
            words[base] = RBC_ASBX(RBC_SUPER_DATA, RBC_A(encoded), to_loop);
        } else {
            RegOpcode flipped = op == RBC_JUMP_IF_FALSE ? RBC_JUMP_IF_TRUE : RBC_JUMP_IF_FALSE;
            words[pc] = RBC_ASBX(flipped, RBC_A(inst), to_loop);
        }
        /* Falling into the old taken target needs no jump at all. */
        words[jpc] = to_taken == 1 ? RBC_ABC(RBC_NOP, 0, 0, 0) : RBC_ASBX(RBC_JUMP, 0, to_taken);
        code->superinstruction_count++;
        pc = jpc;
    }
}

/*
 * Drop the NOPs left by the peepholes: each one still costs a dispatch.
 * Branches into a removed NOP land on the next kept instruction; fused
 * compare-branches lose the NOP words they used to skip.
 */
#if TINYPY_ENABLE_HIR && TINYPY_HIR_GLOBAL_SSA && TINYPY_HIR_OPTIMIZE
/* Remove forward jumps to the following instruction only when that
 * instruction can carry the same trace-line anchor. Leave virtual returns,
 * fused payloads and jumps crossing a source boundary alone. The existing
 * compactor rewrites all incoming branch offsets (including fused branches). */
/* quiet[source op]: no line event can happen there (PyHirHoist::quiet). */
static bool quiet_pc(const RegCode* code, const CodeObject* co, const uint8_t* quiet, int32_t pc) {
    const int32_t ip = pc < code->source_ip.length ? ((const int32_t*)code->source_ip.data)[pc] : -1;
    return quiet && ip >= 0 && ip < co->source_words.length && quiet[ip];
}
static void remove_fallthrough_jumps(RegCode* code, const CodeObject* co, const uint8_t* quiet) {
    if(!co->source_locations.data || !co->source_words.data || code->source_ip.length != code->code.length) return;
    RegBytecode* words = code->code.data;
    const int32_t* ips = code->source_ip.data;


    for(int32_t pc=0; pc+1<code->code.length; ++pc) {
        if(RBC_OP(words[pc]) != RBC_JUMP || RBC_SBX(words[pc]) != 1 || RegCode__trace_store_at(code,pc)) continue;
        RegOpcode next = RBC_OP(words[pc+1]);
        if(next == RBC_NOP || next == RBC_SUPER_DATA) continue;
        int32_t a=ips[pc], b=ips[pc+1];
        if(a < 0 || b < 0 || a >= co->source_words.length || b >= co->source_words.length ||
           b >= co->source_words.length ||
           (!PyHirSource__same_location(co, a, b) && !(quiet_pc(code, co, quiet, pc) && quiet_pc(code, co, quiet, pc + 1))) ||
           (PyHirSource__header(co, b).opcode == OP_RETURN_VALUE && PyHirSource__header(co, b).immediate == BC_RETURN_VIRTUAL)) continue;
        words[pc] = RBC_ABC(RBC_NOP,0,0,0);
    }
}
#endif

static void compact_nops(RegCode* code, int32_t* map) {
    const int32_t n = code->code.length;
    RegBytecode* words = (RegBytecode*)code->code.data;
    int32_t* source = (int32_t*)code->source_ip.data;
    int32_t kept = 0;
    for(int32_t pc = 0; pc < n; pc++) {
        map[pc] = kept;
        if(RBC_OP(words[pc]) != RBC_NOP) kept++;
    }
    map[n] = kept;
    if(kept == n) {
        return;
    }
    /* Every branch target must survive as a real instruction (never the end). */
    for(int32_t pc = 0; pc < n; pc++) {
        const RegOpcode op = RBC_OP(words[pc]);
        int32_t t = -1;
        if(is_relative_jump(op)) t = pc + RBC_SBX(words[pc]);
        if((op == RBC_CMP_BRANCH || op == RBC_CMP_I8_BRANCH) && pc + 1 < n)
            t = pc + 1 + RBC_SBX(words[pc + 1]);
        if(t >= 0 && (t > n || map[t] >= kept)) return;
    }
    for(int32_t pc = 0; pc < n; pc++) {
        const RegBytecode inst = words[pc];
        const RegOpcode op = RBC_OP(inst);
        const int32_t at = map[pc];
        if(is_relative_jump(op)) {
            const int32_t t = map[pc + RBC_SBX(inst)];
            words[pc] = RBC_ASBX(op, RBC_A(inst), t - at);
        } else if(op == RBC_CMP_BRANCH || op == RBC_CMP_I8_BRANCH) {
            const RegBytecode ext = words[pc + 1];
            const int32_t t = map[pc + 1 + RBC_SBX(ext)];
            const int32_t fallthrough = map[pc + 2 + RBC_A(ext)];
            words[pc + 1] = RBC_ASBX(RBC_SUPER_DATA, fallthrough - (at + 2), t - (at + 1));
            pc++; /* the payload is kept right after its branch */
        }
    }
    int32_t out = 0;
    for(int32_t pc = 0; pc < n; pc++) {
        if(RBC_OP(words[pc]) == RBC_NOP) continue;
        words[out] = words[pc];
        source[out] = source[pc];
        out++;
    }
    if(code->trace_stores) for(uint32_t i=0;i<code->trace_stores->count;++i)
        code->trace_stores->entries[i].pc=map[code->trace_stores->entries[i].pc];
    code->code.length = out;
    code->source_ip.length = out;
}

/* The late allocator coalesces a dying MOVE input with its destination but
 * keeps the instruction, leaving `MOVE r <- r`. Drop it when the following
 * instruction has the same source location, which then still raises the
 * line event on every path. Returns whether any instruction became a NOP. */
static bool drop_self_moves(RegCode* code, const CodeObject* co, const uint8_t* quiet) {
    RegBytecode* words = (RegBytecode*)code->code.data;
    const int32_t* source = (const int32_t*)code->source_ip.data;
    bool changed = false;
    for(int32_t pc = 0; pc + 1 < code->code.length; pc++) {
        const RegBytecode w = words[pc];
        if(RBC_OP(w) != RBC_MOVE || RBC_A(w) != RBC_B(w)) continue;
        const int32_t here = source[pc], next = source[pc + 1];
        if(here < 0 || next < 0 || here >= co->source_words.length || next >= co->source_words.length ||
           (!PyHirSource__same_location(co, here, next) && !(quiet && quiet[here]))) continue;
        words[pc] = RBC_ABC(RBC_NOP, 0, 0, 0);
        changed = true;
    }
    return changed;
}

static void init_runtime_sites(RegCode* code) {
    c11_vector__clear(&code->runtime_sites);
    c11_vector__clear(&code->inline_caches);
    const int32_t n = code->code.length;
    if(n > 0) c11_vector__reserve(&code->runtime_sites, n);
    RegRuntimeSite site;
    memset(&site, 0, sizeof(site));
    site.cache_index = REG_IC_NONE;
    site.feedback_index = REG_PROFILE_NONE;
    site.loop_index = REG_PROFILE_NONE;
    RegRuntimeSite* sites = code->runtime_sites.data;
    for(int32_t pc = 0; pc < n; pc++) sites[pc] = site;
    code->runtime_sites.length = n;
    code->quickened_count = 0;
    RegProfile__reset(code);
}

static RegOpcode adaptive_base_opcode(RegOpcode op) {
    switch(op) {
        case RBC_ADD_INT:
        case RBC_ADD_NUM: return RBC_ADD;
        case RBC_SUB_INT:
        case RBC_SUB_NUM: return RBC_SUB;
        case RBC_MUL_INT:
        case RBC_MUL_NUM: return RBC_MUL;
        case RBC_CMP_LT_INT:
        case RBC_CMP_LT_NUM: return RBC_CMP_LT;
        case RBC_CMP_LE_INT:
        case RBC_CMP_LE_NUM: return RBC_CMP_LE;
        case RBC_CMP_EQ_INT:
        case RBC_CMP_EQ_NUM: return RBC_CMP_EQ;
        case RBC_CMP_NE_INT:
        case RBC_CMP_NE_NUM: return RBC_CMP_NE;
        case RBC_CMP_GT_INT:
        case RBC_CMP_GT_NUM: return RBC_CMP_GT;
        case RBC_CMP_GE_INT:
        case RBC_CMP_GE_NUM: return RBC_CMP_GE;
        case RBC_LOAD_GLOBAL_IC: case RBC_LOAD_GLOBAL_CALL_IC: return RBC_LOAD_GLOBAL;
        case RBC_LOAD_ATTR_IC: case RBC_LOAD_ATTR_OP_IC: case RBC_LOAD_ATTR_BRANCH_IC:
            return RBC_LOAD_ATTR;
        case RBC_LOAD_METHOD_IC: case RBC_LOAD_METHOD_CALL_IC: return RBC_LOAD_METHOD;
        case RBC_CALL_IC: return RBC_CALL;
        case RBC_STORE_ATTR_IC: return RBC_STORE_ATTR;
        case RBC_LOAD_NONLOCAL_IC: case RBC_LOAD_NONLOCAL_CALL_IC: return RBC_LOAD_NONLOCAL;
        case RBC_LOAD_SUBSCR_OP: return RBC_LOAD_SUBSCR;
        case RBC_LOAD_SUBSCR_BRANCH: return RBC_LOAD_SUBSCR;
        case RBC_ADD_I8_COMMIT: return RBC_ADD_I8;
        case RBC_SUB_I8_COMMIT: return RBC_SUB_I8;
        case RBC_MUL_I8_COMMIT: return RBC_MUL_I8;
        case RBC_FOR_GENERATOR:
        case RBC_FOR_ARRAY2D:
        case RBC_FOR_LIST:
        case RBC_FOR_TUPLE:
        case RBC_FOR_DICT:
        case RBC_FOR_DICT_UNPACK:
        case RBC_FOR_UNPACK:
        case RBC_FOR_RANGE:
        case RBC_FOR_STR: return RBC_FOR_ITER;
        default: return op;
    }
}

static uint32_t specialize_static_fusions(RegCode* code) {
    uint32_t count = 0;
    for(int32_t pc = 0; pc < code->code.length; pc++) {
        RegBytecode* word = c11__at(RegBytecode, &code->code, pc);
        const RegOpcode op = RBC_OP(*word);
        if(op == RBC_FOR_ITER && RegCode__iter_unpack_offset(code, pc) > 0) {
            *word = (*word & ~UINT32_C(0xFF)) | (uint32_t)RBC_FOR_UNPACK;
            count++;
        } else if(op == RBC_LOAD_SUBSCR) {
            const RegBytecode* words = (const RegBytecode*)code->code.data;
            const int offset = reg_subscr_binary_offset(words, code->code.length, pc + 1, RBC_A(*word));
            if(offset >= 0 && !reg_binary_feeds_commit(words, code->code.length, pc + 1 + offset)) {
                *word = (*word & ~UINT32_C(0xFF)) | (uint32_t)RBC_LOAD_SUBSCR_OP;
                count++;
            }
        }
    }
    /* Which instructions may form an interpreter superinstruction at run time. */
    const int length = code->code.length;
    if(code->fusion) py_free(code->fusion);
    code->fusion = py_malloc((size_t)(length > 0 ? length : 1));
    if(code->fusion == NULL) c11__abort("out of memory");
    const RegBytecode* words = (const RegBytecode*)code->code.data;
    for(int pc = 0; pc < length; pc++) code->fusion[pc] = reg_fusion_hint(words, length, pc);
    return count;
}

void RegCode__reset_runtime(RegCode* code) {
    if(code == NULL) return;
    RegBytecode* words = (RegBytecode*)code->code.data;
    for(int32_t pc = 0; pc < code->code.length; pc++) {
        RegOpcode op = RBC_OP(words[pc]);
        RegOpcode base = adaptive_base_opcode(op);
        if(base != op) words[pc] = (words[pc] & ~UINT32_C(0xFF)) | (uint32_t)base;
    }
    /* Handler addresses follow the opcodes: rebuilt on the next entry. */
    if(code->handlers) py_free(code->handlers);
    if(code->slow_handlers) py_free(code->slow_handlers);
    if(code->prof_handlers) py_free(code->prof_handlers);
    code->handlers = code->slow_handlers = code->prof_handlers = NULL;
    (void)specialize_static_fusions(code);
    init_runtime_sites(code);
}

void RegCode__reset_profile(RegCode* code) { RegProfile__reset(code); }

static bool prepare_runtime(RegCode* code, const CodeObject* co, RegLowerError* error,
                            FrontendArena* arena, bool hir_rewritten, bool fresh_lowering, const uint8_t* quiet) {
    if(code == NULL || co == NULL) {
        set_error(error, REG_LOWER_INVALID_BYTECODE, -1, "null register bytecode");
        return false;
    }
    if(!RegCode__verify(code, co, error)) return false;
    size_t scratch_count = (size_t)code->code.length + 1;
    if(scratch_count > SIZE_MAX / sizeof(int32_t)) {
        set_error(error, REG_LOWER_OOM, -1, "register optimizer scratch size overflow");
        return false;
    }
    int32_t* scratch = FrontendArena__alloc(arena, scratch_count * sizeof(int32_t));
    if(scratch == NULL) {
        set_error(error, REG_LOWER_OOM, -1, "out of memory during register optimization");
        return false;
    }
    code->superinstruction_count = 0;
    optimize_superinstructions(code, (uint8_t*)scratch);
    invert_branches_over_jumps(code, (uint8_t*)scratch);
#if TINYPY_ENABLE_HIR && TINYPY_HIR_GLOBAL_SSA && TINYPY_HIR_OPTIMIZE
    if(hir_rewritten) remove_fallthrough_jumps(code, co, quiet);
#else
    (void)hir_rewritten;
#endif
    compact_nops(code, scratch);
#if TINYPY_ENABLE_HIR && TINYPY_HIR_REGALLOC
    if(fresh_lowering) {
        (void)PyHirRegAlloc__compact(code, co);
        if(drop_self_moves(code, co, quiet)) compact_nops(code, scratch);
    }
#else
    (void)fresh_lowering;
#endif
    code->superinstruction_count += specialize_static_fusions(code);
    if(!RegCode__verify(code, co, error)) return false;
    code->trivial_return = 0;
    if(code->code.length > 0) {
        RegBytecode first = c11__getitem(RegBytecode, &code->code, 0);
        RegOpcode op = RBC_OP(first);
        bool trivial = code->code.length == 1 &&
                       (op == RBC_RETURN_NONE ||
                        (op == RBC_RETURN && RBC_A(first) < co->nlocals));
        if(code->code.length == 2) {
            RegBytecode last = c11__getitem(RegBytecode, &code->code, 1);
            trivial = RBC_OP(last) == RBC_RETURN && RBC_A(last) == RBC_A(first) &&
                      (op == RBC_LOAD_CONST || op == RBC_LOAD_NONE || op == RBC_LOAD_BOOL ||
                       op == RBC_LOAD_I16 || op == RBC_LOAD_ELLIPSIS);
        }
        if(trivial) code->trivial_return = first;
    }
    shrink_vector(&code->code);
    shrink_vector(&code->source_ip);
    init_runtime_sites(code);
    return true;
}


bool RegCode__prepare_runtime(RegCode* code, const CodeObject* co, RegLowerError* error) {
    FrontendArena arena = {0};
    bool ok = prepare_runtime(code, co, error, &arena, false, false, NULL);
    FrontendArena__destroy(&arena);
    return ok;
}

static bool verify_reg(const RegCode* code, uint32_t reg) {
    return reg < code->nregs;
}

static bool verify_range(const RegCode* code, uint32_t base, uint32_t count) {
    return count == 0 || (base < code->nregs && base + count <= code->nregs);
}

bool RegCode__verify(const RegCode* code, const CodeObject* co, RegLowerError* error) {
    if(code == NULL || co == NULL || code->code.length != code->source_ip.length || code->nregs > 256u) {
        set_error(error, REG_LOWER_INVALID_BYTECODE, -1, "invalid register-bytecode container");
        return false;
    }

    if(code->trace_stores) {
        const RegTraceStores* t=code->trace_stores;
        int32_t prev_pc=-1, prev_ip=-1;
        bool valid=t->count && t->count<=(uint32_t)co->source_words.length/2u;
        for(uint32_t i=0;valid && i<t->count;++i) {
            RegTraceStore v=t->entries[i];
            valid=v.pc>=0 && v.pc<code->code.length && v.pc>=prev_pc &&
                  v.literal_ip>=0 && v.literal_ip<co->source_words.length-1 && v.literal_ip>prev_ip;
            if(!valid) break;
            PyHirSourceHeader h=PyHirSource__header(co,v.literal_ip), store=PyHirSource__header(co,v.literal_ip+1);
            valid=store.opcode==OP_STORE_FAST && store.immediate<co->nlocals &&
                v.literal_ip+1<c11__getitem(int32_t,&code->source_ip,v.pc) &&
                RBC_OP(c11__getitem(RegBytecode,&code->code,v.pc))!=RBC_SUPER_DATA;
            switch((Opcode)h.opcode) {
                case OP_LOAD_SMALL_INT: case OP_LOAD_TRUE: case OP_LOAD_FALSE: case OP_LOAD_NONE: break;
                case OP_LOAD_CONST:
                    if(h.immediate>=co->consts.length || !co->consts.data) valid=false;
                    else { py_Type type=c11__getitem(py_TValue,&co->consts,h.immediate).type;
                        valid=valid && (type==tp_int || type==tp_bool || type==tp_float || type==tp_NoneType); }
                    break;
                default: valid=false;
            }
            prev_pc=v.pc; prev_ip=v.literal_ip;
        }
        if(!valid) {
            set_error(error,REG_LOWER_INVALID_BYTECODE,-1,"invalid scalar trace replay table");
            return false;
        }
    }
    for(int32_t pc = 0; pc < code->code.length; pc++) {
        RegBytecode inst = c11__getitem(RegBytecode, &code->code, pc);
        RegOpcode op = RBC_OP(inst);
        uint32_t a = RBC_A(inst), b = RBC_B(inst), c = RBC_C(inst), bx = RBC_BX(inst);
        bool ok = true;

        if((unsigned)op >= RBC__COUNT) ok = false;
        switch(op) {
            case RBC_NOP: break;
            case RBC_MOVE: ok = verify_reg(code, a) && verify_reg(code, b); break;
            case RBC_CHECK_BOUND: ok = a < (uint32_t)co->nlocals; break;
            case RBC_MAKE_CELL: case RBC_DELETE_DEREF:
                ok = a < (uint32_t)co->nlocals; break;
            case RBC_STORE_CLOSURE:
                ok = verify_reg(code, a) && bx < (uint32_t)co->names.length; break;
            case RBC_LOAD_DEREF: case RBC_STORE_DEREF:
                ok = verify_reg(code, a) && bx < (uint32_t)co->nlocals; break;
            case RBC_LOAD_CONST:
                ok = verify_reg(code, a) && bx < (uint32_t)co->consts.length;
                break;
            case RBC_LOAD_NONE:
            case RBC_LOAD_NIL:
            case RBC_LOAD_ELLIPSIS:
            case RBC_LOAD_I16: ok = verify_reg(code, a); break;
            case RBC_LOAD_BOOL:
                ok = verify_reg(code,a) && ((b <= 1u && (!c || c-1u < (uint32_t)co->nlocals)) ||
                    (b==RBC_BOOL_VIRTUAL_GUARD && code->no_jit && (!c || c-1u < code->nregs)) ||
                    (b==RBC_BOOL_NUMERIC_GUARD && code->no_jit && c && c-1u < code->nregs) ||
                    (b>=RBC_BOOL_TUPLE_GUARD && b<RBC_BOOL_TUPLE_GUARD+8u && code->no_jit && c && c-1u < code->nregs));
                break;
            case RBC_LOAD_NAME_INT:
            case RBC_LOAD_GLOBAL:
            case RBC_LOAD_GLOBAL_IC:
            case RBC_LOAD_GLOBAL_CALL_IC:
            case RBC_LOAD_NONLOCAL:
            case RBC_LOAD_NONLOCAL_IC:
            case RBC_LOAD_NONLOCAL_CALL_IC:
            case RBC_LOAD_ATTR:
            case RBC_LOAD_ATTR_IC:
            case RBC_LOAD_ATTR_OP_IC:
            case RBC_LOAD_ATTR_BRANCH_IC:
            case RBC_LOAD_METHOD:
            case RBC_LOAD_METHOD_IC:
            case RBC_LOAD_METHOD_CALL_IC:
            case RBC_STORE_GLOBAL:
            case RBC_STORE_ATTR:
            case RBC_STORE_ATTR_IC:
            case RBC_DELETE_ATTR:
                if(is_attr_access(op) && RBC_ATTR_IS3(inst)) {
                    /* Three-address form: only decoded in builds without the JIT. */
                    ok = verify_reg(code, a) && verify_reg(code, RBC_ATTR_OBJECT(inst, 0)) &&
                         RBC_B(inst) < (uint32_t)co->names.length;
                    if(op == RBC_LOAD_METHOD || op == RBC_LOAD_METHOD_IC || op == RBC_LOAD_METHOD_CALL_IC)
                        ok = ok && verify_reg(code, a + 1u);
                    break;
                }
                ok = verify_reg(code, a) && bx < (uint32_t)co->names.length;
                if(op == RBC_LOAD_METHOD || op == RBC_LOAD_METHOD_IC ||
                   op == RBC_LOAD_METHOD_CALL_IC || op == RBC_STORE_ATTR || op == RBC_STORE_ATTR_IC)
                    ok = ok && verify_reg(code, a + 1u);
                break;
            case RBC_LOAD_FUNCTION:
                ok = verify_reg(code, a) && bx < (uint32_t)co->func_decls.length;
                break;
            case RBC_BUILD_BYTES:
            case RBC_FORMAT_STRING:
                ok = verify_reg(code, a) && bx < (uint32_t)co->consts.length;
                break;
            case RBC_LOAD_SUBSCR:
            case RBC_LOAD_SUBSCR_OP:
            case RBC_LOAD_SUBSCR_BRANCH:
            case RBC_STORE_SUBSCR:
            case RBC_ADD:
            case RBC_SUB:
            case RBC_MUL:
            case RBC_TRUEDIV:
            case RBC_FLOORDIV:
            case RBC_MOD:
            case RBC_POW:
            case RBC_LSHIFT:
            case RBC_RSHIFT:
            case RBC_BITAND:
            case RBC_BITOR:
            case RBC_BITXOR:
            case RBC_MATMUL:
            case RBC_CMP_LT:
            case RBC_CMP_LE:
            case RBC_CMP_EQ:
            case RBC_CMP_NE:
            case RBC_CMP_GT:
            case RBC_CMP_GE:
            case RBC_ADD_INT:
            case RBC_SUB_INT:
            case RBC_MUL_INT:
            case RBC_ADD_NUM:
            case RBC_SUB_NUM:
            case RBC_MUL_NUM:
            case RBC_CMP_LT_INT:
            case RBC_CMP_LE_INT:
            case RBC_CMP_EQ_INT:
            case RBC_CMP_NE_INT:
            case RBC_CMP_GT_INT:
            case RBC_CMP_GE_INT:
            case RBC_CMP_LT_NUM:
            case RBC_CMP_LE_NUM:
            case RBC_CMP_EQ_NUM:
            case RBC_CMP_NE_NUM:
            case RBC_CMP_GT_NUM:
            case RBC_CMP_GE_NUM:
            case RBC_IS:
            case RBC_IS_NOT:
            case RBC_CONTAINS:
            case RBC_NOT_CONTAINS:
            case RBC_DICT_ADD:
            case RBC_MATCH_PATTERN:
                ok = verify_reg(code, a) && verify_reg(code, b) && verify_reg(code, c);
                break;
            case RBC_DELETE_FAST: ok = a < (uint32_t)co->nlocals; break;
            case RBC_DELETE_SUBSCR:
            case RBC_LIST_APPEND:
                ok = verify_reg(code, a) && verify_reg(code, b);
                break;
            case RBC_BUILD_IMAG:
            case RBC_BUILD_SLICE:
                ok = verify_reg(code, a);
                if(op == RBC_BUILD_SLICE) ok = ok && verify_range(code, a, 3);
                break;
            case RBC_BUILD_TUPLE:
            case RBC_BUILD_LIST:
            case RBC_BUILD_STRING:
                ok = verify_reg(code, a) && verify_range(code, b, c);
                break;
            case RBC_BUILD_DICT:
                ok = verify_reg(code, a) && verify_range(code, b, c * 2u);
                break;
            case RBC_NEG:
            case RBC_NOT:
            case RBC_INVERT:
            case RBC_POS:
            case RBC_GET_ITER:
                ok = verify_reg(code, a) && verify_reg(code, b);
                break;
            case RBC_FOR_ITER:
            case RBC_FOR_GENERATOR:
            case RBC_FOR_ARRAY2D:
            case RBC_FOR_LIST:
            case RBC_FOR_TUPLE:
            case RBC_FOR_DICT:
            case RBC_FOR_DICT_UNPACK:
            case RBC_FOR_UNPACK:
            case RBC_FOR_RANGE:
            case RBC_FOR_STR: {
                int32_t target = pc + RBC_SBX(inst);
                ok = verify_range(code, a, 2) && target >= 0 && target < code->code.length;
                break;
            }
            case RBC_JUMP: {
                int32_t target = pc + RBC_SBX(inst);
                ok = target >= 0 && target < code->code.length;
                break;
            }
            case RBC_JUMP_IF_FALSE:
            case RBC_JUMP_IF_TRUE:
            case RBC_JUMP_IF_TRUE_OR_POP:
            case RBC_JUMP_IF_FALSE_OR_POP: {
                int32_t target = pc + RBC_SBX(inst);
                ok = verify_reg(code, a) && target >= 0 && target < code->code.length;
                break;
            }
            case RBC_SHORTCUT_IF_FALSE_OR_POP:
            case RBC_JUMP_IF_NOT_MATCH: {
                int32_t target = pc + RBC_SBX(inst);
                ok = verify_range(code, a, 2) && target >= 0 && target < code->code.length;
                break;
            }
            case RBC_CALL:
            case RBC_CALL_IC: {
                uint32_t window = 2u + b + c * 2u;
                ok = verify_range(code, a, window);
                break;
            }
            case RBC_ADD_I8:
            case RBC_SUB_I8:
            case RBC_MUL_I8:
            case RBC_ADD_I8_COMMIT:
            case RBC_SUB_I8_COMMIT:
            case RBC_MUL_I8_COMMIT:
            case RBC_CMP_LT_I8:
            case RBC_CMP_LE_I8:
            case RBC_CMP_EQ_I8:
            case RBC_CMP_NE_I8:
            case RBC_CMP_GT_I8:
            case RBC_CMP_GE_I8:
                ok = verify_reg(code, a) && verify_reg(code, b);
                break;
            case RBC_CMP_BRANCH:
            case RBC_CMP_I8_BRANCH: {
                if(!verify_reg(code, a) ||
                   (op == RBC_CMP_BRANCH && !verify_reg(code, b)) ||
                   (c & REG_CMP_BRANCH_CODE_MASK) > REG_CMP_GE || pc + 1 >= code->code.length) {
                    ok = false;
                    break;
                }
                RegBytecode ext = c11__getitem(RegBytecode, &code->code, pc + 1);
                if(RBC_OP(ext) != RBC_SUPER_DATA) {
                    ok = false;
                    break;
                }
                int32_t target = (pc + 1) + RBC_SBX(ext);
                ok = target >= 0 && target < code->code.length;
                break;
            }
            case RBC_SUPER_DATA:
                if(pc <= 0) {
                    ok = false;
                } else {
                    RegOpcode prev = RBC_OP(c11__getitem(RegBytecode, &code->code, pc - 1));
                    ok = prev == RBC_CMP_BRANCH || prev == RBC_CMP_I8_BRANCH;
                }
                break;
            case RBC_UNPACK_SEQUENCE:
                ok = verify_reg(code, b) && verify_range(code, a, c);
                break;
            case RBC_UNPACK_EX:
                ok = verify_range(code, a, b + c + 1u);
                break;
            case RBC_END_TRY:
            case RBC_HANDLE_EXCEPTION:
            case RBC_RE_RAISE: break;
            case RBC_BEGIN_TRY: {
                int32_t target = pc + RBC_SBX(inst);
                ok = target > pc && target < code->code.length;
                break;
            }
            case RBC_PRINT_EXPR:
            case RBC_IMPORT_STAR:
            case RBC_WITH_EXIT: ok = verify_reg(code, a); break;
            case RBC_LOAD_NAME:
            case RBC_STORE_NAME:
            case RBC_LOAD_CLASS_GLOBAL:
            case RBC_BEGIN_CLASS:
            case RBC_END_CLASS:
            case RBC_STORE_CLASS_ATTR:
            case RBC_ADD_CLASS_ANNOTATION:
                ok = verify_reg(code, a) && bx < (uint32_t)co->names.length;
                break;
            case RBC_DELETE_GLOBAL:
            case RBC_DELETE_NAME: ok = bx < (uint32_t)co->names.length; break;
            case RBC_IMPORT_PATH: ok = verify_reg(code, a) && bx < (uint32_t)co->consts.length; break;
            case RBC_BUILD_SET: ok = verify_reg(code, a) && verify_range(code, b, c); break;
            case RBC_SET_ADD:
            case RBC_UNARY_STAR:
            case RBC_WITH_ENTER: ok = verify_reg(code, a) && verify_reg(code, b); break;
            case RBC_CALL_VARGS: ok = verify_range(code, a, 2u + b + c * 2u); break;
            case RBC_YIELD: ok = b == 1 || verify_reg(code, a); break;
            case RBC_YIELD_RESUME:
            case RBC_AWAIT:
            case RBC_PUSH_EXCEPTION: ok = verify_reg(code, a); break;
            case RBC_GET_AWAITABLE:
            case RBC_GET_AITER:
            case RBC_GET_ANEXT:
            case RBC_EXCEPTION_MATCH: ok = verify_reg(code, a) && verify_reg(code, b); break;
            case RBC_ASYNC_WITH_ENTER: ok = verify_range(code, a, 3) && verify_reg(code, b) && c <= 1; break;
            case RBC_ASYNC_WITH_EXIT: ok = verify_range(code, a, 2) && b <= 1; break;
            case RBC_END_ASYNC_FOR: {
                int32_t target = pc + RBC_SBX(inst);
                ok = target >= 0 && target < code->code.length;
                break;
            }
            case RBC_RETURN: ok = verify_reg(code, a); break;
            case RBC_RETURN_NONE: break;
            case RBC_RAISE: ok = b <= 3 && (b >= 2 || verify_reg(code, a)); break;
            default: ok = false; break;
        }

        if(!ok) {
            set_error(error,
                      REG_LOWER_INVALID_BYTECODE,
                      c11__getitem(int32_t, &code->source_ip, pc),
                      "invalid %s at register pc %d",
                      RegOpcode__name(op),
                      pc);
            return false;
        }
    }
    return true;
}

int RegCode__iter_unpack_offset(const RegCode* code, int32_t pc) {
    if(pc < 0 || pc >= code->code.length) return 0;
    const unsigned item = RBC_A(c11__getitem(RegBytecode, &code->code, pc)) + 1u;
    for(int offset = 1; offset <= 4 && pc + offset < code->code.length; offset++) {
        const RegBytecode word = c11__getitem(RegBytecode, &code->code, pc + offset);
        const RegOpcode op = RBC_OP(word);
        if(op == RBC_UNPACK_SEQUENCE)
            return RBC_B(word) == item && RBC_A(word) + RBC_C(word) <= code->nregs ? offset : 0;
        if(op == RBC_NOP) continue;
        if((op != RBC_MOVE && op != RBC_LOAD_I16 && op != RBC_LOAD_CONST) || RBC_A(word) == item)
            return 0;
    }
    return 0;
}

bool RegCode__lower(RegCode* out, const CodeObject* co, RegLowerError* error) {
    /* Module, class-body and exec/eval code runs once per execution: never compiled. */
    if(out) out->no_jit = true;
    FrontendArena arena = {0};
    bool ok = lower_impl(out, &arena, co, 0, error,true,NULL,NULL);
    FrontendArena__destroy(&arena);
    return ok;
}

#if TINYPY_HIR_RANGE_VERSIONING
/* Register code lowered from a versioned view (hir_version.h): map its source
 * IDs back to the persistent CodeObject. Both copies of an operation share
 * one ID; an in-place call lends its window only if both copies may. Trace
 * replay entries (frame DSE) name view IDs: give up versioning then. */
static bool version_remap(RegCode* out, const PyHirVersioned* v, const CodeObject* co) {
    if(out->trace_stores) return false;
    int32_t* ips = out->source_ip.data;
    for(int32_t pc = 0; pc < out->source_ip.length; pc++) {
        if(ips[pc] < 0) continue;
        if(ips[pc] >= v->count) return false;
        ips[pc] = v->origin[ips[pc]];
    }
    if(out->inplace_calls) {
        const int32_t n = co->source_words.length;
        uint8_t* calls = py_malloc((size_t)n);
        if(calls == NULL) return false;
        memset(calls, 2, (size_t)n); /* 2: no copy seen yet */
        for(int32_t ip = 0; ip < v->count; ip++) {
            uint8_t* flag = &calls[v->origin[ip]];
            *flag = *flag == 2 ? out->inplace_calls[ip] : (uint8_t)(*flag & out->inplace_calls[ip]);
        }
        for(int32_t ip = 0; ip < n; ip++) if(calls[ip] == 2) calls[ip] = 0;
        py_free(out->inplace_calls);
        out->inplace_calls = calls;
    }
    return true;
}
#endif

static bool lower_function(RegCode* out, const FuncDecl* decl, RegLowerError* error,
                           const PyHirParser* seed, bool* used_seed) {
    if(decl == NULL) {
        set_error(error, REG_LOWER_INVALID_BYTECODE, -1, "null FuncDecl");
        return false;
    }
    uint64_t entry_bound = PyHirCfg__entry_bound(decl);
    FrontendArena arena = {0};
#if TINYPY_HIR_RANGE_VERSIONING
    /* Range loops get a guarded fast copy; on any failure lower the original. */
    if(seed == NULL) {
        PyHirVersioned v;
        if(PyHirVersion__build(&v, &decl->code)) {
            bool ok = lower_impl(out, &arena, &v.view, entry_bound, error, true, NULL, NULL) &&
                      version_remap(out, &v, &decl->code);
            PyHirVersion__destroy(&v);
            FrontendArena__destroy(&arena);
            if(ok) return true;
            arena = (FrontendArena){0};
        }
    }
#endif
    bool ok = lower_impl(out, &arena, &decl->code, entry_bound, error,true,seed,used_seed);
    FrontendArena__destroy(&arena);
    return ok;
}

bool RegCode__lower_function(RegCode* out, const FuncDecl* decl, RegLowerError* error) {
    return lower_function(out, decl, error, NULL, NULL);
}

bool RegCode__lower_parser_function(RegCode* out, const FuncDecl* decl,
                                    const PyHirParser* seed, RegLowerError* error) {
    bool used = false;
    return seed && lower_function(out, decl, error, seed, &used) && used;
}

const char* RegOpcode__name(RegOpcode op) {
    static const char* names[RBC__COUNT] = {
        [RBC_YIELD_RESUME] = "YIELD_RESUME",
        [RBC_GET_AWAITABLE] = "GET_AWAITABLE",
        [RBC_AWAIT] = "AWAIT",
        [RBC_GET_AITER] = "GET_AITER",
        [RBC_GET_ANEXT] = "GET_ANEXT",
        [RBC_END_ASYNC_FOR] = "END_ASYNC_FOR",
        [RBC_ASYNC_WITH_ENTER] = "ASYNC_WITH_ENTER",
        [RBC_ASYNC_WITH_EXIT] = "ASYNC_WITH_EXIT",
        [RBC_BEGIN_TRY] = "BEGIN_TRY",
        [RBC_END_TRY] = "END_TRY",
        [RBC_HANDLE_EXCEPTION] = "HANDLE_EXCEPTION",
        [RBC_EXCEPTION_MATCH] = "EXCEPTION_MATCH",
        [RBC_PUSH_EXCEPTION] = "PUSH_EXCEPTION",
        [RBC_RE_RAISE] = "RE_RAISE",
        [RBC_YIELD] = "YIELD",
        [RBC_PRINT_EXPR] = "PRINT_EXPR",
        [RBC_LOAD_NAME] = "LOAD_NAME",
        [RBC_STORE_NAME] = "STORE_NAME",
        [RBC_DELETE_NAME] = "DELETE_NAME",
        [RBC_LOAD_CLASS_GLOBAL] = "LOAD_CLASS_GLOBAL",
        [RBC_IMPORT_PATH] = "IMPORT_PATH",
        [RBC_IMPORT_STAR] = "IMPORT_STAR",
        [RBC_BEGIN_CLASS] = "BEGIN_CLASS",
        [RBC_END_CLASS] = "END_CLASS",
        [RBC_STORE_CLASS_ATTR] = "STORE_CLASS_ATTR",
        [RBC_ADD_CLASS_ANNOTATION] = "ADD_CLASS_ANNOTATION",
        [RBC_BUILD_SET] = "BUILD_SET",
        [RBC_SET_ADD] = "SET_ADD",
        [RBC_UNARY_STAR] = "UNARY_STAR",
        [RBC_CALL_VARGS] = "CALL_VARGS",
        [RBC_WITH_ENTER] = "WITH_ENTER",
        [RBC_WITH_EXIT] = "WITH_EXIT",
        [RBC_NOP] = "NOP",
        [RBC_MOVE] = "MOVE",
        [RBC_CHECK_BOUND] = "CHECK_BOUND",
        [RBC_LOAD_CONST] = "LOAD_CONST",
        [RBC_LOAD_NONE] = "LOAD_NONE",
        [RBC_LOAD_NIL] = "LOAD_NIL",
        [RBC_LOAD_ELLIPSIS] = "LOAD_ELLIPSIS",
        [RBC_LOAD_BOOL] = "LOAD_BOOL",
        [RBC_LOAD_I16] = "LOAD_I16",
        [RBC_LOAD_NAME_INT] = "LOAD_NAME_INT",
        [RBC_LOAD_GLOBAL] = "LOAD_GLOBAL",
        [RBC_LOAD_NONLOCAL] = "LOAD_NONLOCAL",
        [RBC_LOAD_FUNCTION] = "LOAD_FUNCTION",
        [RBC_LOAD_ATTR] = "LOAD_ATTR",
        [RBC_LOAD_ATTR_OP_IC] = "LOAD_ATTR_OP_IC",
        [RBC_LOAD_ATTR_BRANCH_IC] = "LOAD_ATTR_BRANCH_IC",
        [RBC_LOAD_METHOD] = "LOAD_METHOD",
        [RBC_LOAD_METHOD_CALL_IC] = "LOAD_METHOD_CALL_IC",
        [RBC_LOAD_SUBSCR] = "LOAD_SUBSCR",
        [RBC_LOAD_SUBSCR_OP] = "LOAD_SUBSCR_OP",
        [RBC_LOAD_SUBSCR_BRANCH] = "LOAD_SUBSCR_BRANCH",
        [RBC_STORE_GLOBAL] = "STORE_GLOBAL",
        [RBC_STORE_ATTR] = "STORE_ATTR",
        [RBC_STORE_SUBSCR] = "STORE_SUBSCR",
        [RBC_DELETE_FAST] = "DELETE_FAST",
        [RBC_MAKE_CELL] = "MAKE_CELL",
        [RBC_LOAD_DEREF] = "LOAD_DEREF",
        [RBC_STORE_DEREF] = "STORE_DEREF",
        [RBC_DELETE_DEREF] = "DELETE_DEREF",
        [RBC_STORE_CLOSURE] = "STORE_CLOSURE",
        [RBC_DELETE_GLOBAL] = "DELETE_GLOBAL",
        [RBC_DELETE_ATTR] = "DELETE_ATTR",
        [RBC_DELETE_SUBSCR] = "DELETE_SUBSCR",
        [RBC_BUILD_IMAG] = "BUILD_IMAG",
        [RBC_BUILD_BYTES] = "BUILD_BYTES",
        [RBC_BUILD_TUPLE] = "BUILD_TUPLE",
        [RBC_BUILD_LIST] = "BUILD_LIST",
        [RBC_BUILD_DICT] = "BUILD_DICT",
        [RBC_BUILD_SLICE] = "BUILD_SLICE",
        [RBC_BUILD_STRING] = "BUILD_STRING",
        [RBC_ADD] = "ADD",
        [RBC_SUB] = "SUB",
        [RBC_MUL] = "MUL",
        [RBC_TRUEDIV] = "TRUEDIV",
        [RBC_FLOORDIV] = "FLOORDIV",
        [RBC_MOD] = "MOD",
        [RBC_POW] = "POW",
        [RBC_LSHIFT] = "LSHIFT",
        [RBC_RSHIFT] = "RSHIFT",
        [RBC_BITAND] = "BITAND",
        [RBC_BITOR] = "BITOR",
        [RBC_BITXOR] = "BITXOR",
        [RBC_MATMUL] = "MATMUL",
        [RBC_CMP_LT] = "CMP_LT",
        [RBC_CMP_LE] = "CMP_LE",
        [RBC_CMP_EQ] = "CMP_EQ",
        [RBC_CMP_NE] = "CMP_NE",
        [RBC_CMP_GT] = "CMP_GT",
        [RBC_CMP_GE] = "CMP_GE",
        [RBC_IS] = "IS",
        [RBC_IS_NOT] = "IS_NOT",
        [RBC_CONTAINS] = "CONTAINS",
        [RBC_NOT_CONTAINS] = "NOT_CONTAINS",
        [RBC_NEG] = "NEG",
        [RBC_NOT] = "NOT",
        [RBC_INVERT] = "INVERT",
        [RBC_POS] = "POS",
        [RBC_GET_ITER] = "GET_ITER",
        [RBC_FOR_ITER] = "FOR_ITER",
        [RBC_JUMP] = "JUMP",
        [RBC_JUMP_IF_FALSE] = "JUMP_IF_FALSE",
        [RBC_JUMP_IF_TRUE] = "JUMP_IF_TRUE",
        [RBC_JUMP_IF_TRUE_OR_POP] = "JUMP_IF_TRUE_OR_POP",
        [RBC_JUMP_IF_FALSE_OR_POP] = "JUMP_IF_FALSE_OR_POP",
        [RBC_SHORTCUT_IF_FALSE_OR_POP] = "SHORTCUT_IF_FALSE_OR_POP",
        [RBC_JUMP_IF_NOT_MATCH] = "JUMP_IF_NOT_MATCH",
        [RBC_CALL] = "CALL",
        [RBC_LIST_APPEND] = "LIST_APPEND",
        [RBC_DICT_ADD] = "DICT_ADD",
        [RBC_UNPACK_SEQUENCE] = "UNPACK_SEQUENCE",
        [RBC_UNPACK_EX] = "UNPACK_EX",
        [RBC_MATCH_PATTERN] = "MATCH_PATTERN",
        [RBC_FORMAT_STRING] = "FORMAT_STRING",
        [RBC_RETURN] = "RETURN",
        [RBC_RETURN_NONE] = "RETURN_NONE",
        [RBC_RAISE] = "RAISE",
        [RBC_ADD_INT] = "ADD_INT",
        [RBC_SUB_INT] = "SUB_INT",
        [RBC_MUL_INT] = "MUL_INT",
        [RBC_ADD_NUM] = "ADD_NUM",
        [RBC_SUB_NUM] = "SUB_NUM",
        [RBC_MUL_NUM] = "MUL_NUM",
        [RBC_CMP_LT_INT] = "CMP_LT_INT",
        [RBC_CMP_LE_INT] = "CMP_LE_INT",
        [RBC_CMP_EQ_INT] = "CMP_EQ_INT",
        [RBC_CMP_NE_INT] = "CMP_NE_INT",
        [RBC_CMP_GT_INT] = "CMP_GT_INT",
        [RBC_CMP_GE_INT] = "CMP_GE_INT",
        [RBC_CMP_LT_NUM] = "CMP_LT_NUM",
        [RBC_CMP_LE_NUM] = "CMP_LE_NUM",
        [RBC_CMP_EQ_NUM] = "CMP_EQ_NUM",
        [RBC_CMP_NE_NUM] = "CMP_NE_NUM",
        [RBC_CMP_GT_NUM] = "CMP_GT_NUM",
        [RBC_CMP_GE_NUM] = "CMP_GE_NUM",
        [RBC_LOAD_GLOBAL_IC] = "LOAD_GLOBAL_IC",
        [RBC_LOAD_GLOBAL_CALL_IC] = "LOAD_GLOBAL_CALL_IC",
        [RBC_LOAD_ATTR_IC] = "LOAD_ATTR_IC",
        [RBC_LOAD_METHOD_IC] = "LOAD_METHOD_IC",
        [RBC_CALL_IC] = "CALL_IC",
        [RBC_STORE_ATTR_IC] = "STORE_ATTR_IC",
        [RBC_LOAD_NONLOCAL_IC] = "LOAD_NONLOCAL_IC",
        [RBC_LOAD_NONLOCAL_CALL_IC] = "LOAD_NONLOCAL_CALL_IC",
        [RBC_FOR_GENERATOR] = "FOR_GENERATOR",
        [RBC_FOR_ARRAY2D] = "FOR_ARRAY2D",
        [RBC_FOR_LIST] = "FOR_LIST",
        [RBC_FOR_TUPLE] = "FOR_TUPLE",
        [RBC_FOR_DICT] = "FOR_DICT",
        [RBC_FOR_DICT_UNPACK] = "FOR_DICT_UNPACK",
        [RBC_FOR_UNPACK] = "FOR_UNPACK",
        [RBC_FOR_RANGE] = "FOR_RANGE",
        [RBC_FOR_STR] = "FOR_STR",
        [RBC_ADD_I8] = "ADD_I8",
        [RBC_ADD_I8_COMMIT] = "ADD_I8_COMMIT",
        [RBC_SUB_I8_COMMIT] = "SUB_I8_COMMIT",
        [RBC_MUL_I8_COMMIT] = "MUL_I8_COMMIT",
        [RBC_SUB_I8] = "SUB_I8",
        [RBC_MUL_I8] = "MUL_I8",
        [RBC_CMP_LT_I8] = "CMP_LT_I8",
        [RBC_CMP_LE_I8] = "CMP_LE_I8",
        [RBC_CMP_EQ_I8] = "CMP_EQ_I8",
        [RBC_CMP_NE_I8] = "CMP_NE_I8",
        [RBC_CMP_GT_I8] = "CMP_GT_I8",
        [RBC_CMP_GE_I8] = "CMP_GE_I8",
        [RBC_CMP_BRANCH] = "CMP_BRANCH",
        [RBC_CMP_I8_BRANCH] = "CMP_I8_BRANCH",
        [RBC_SUPER_DATA] = "SUPER_DATA",
    };
    if((unsigned)op >= RBC__COUNT || names[op] == NULL) return "<invalid>";
    return names[op];
}

const char* RegLowerStatus__name(RegLowerStatus status) {
    switch(status) {
        case REG_LOWER_OK: return "ok";
        case REG_LOWER_UNSUPPORTED: return "unsupported";
        case REG_LOWER_INVALID_BYTECODE: return "invalid-bytecode";
        case REG_LOWER_STACK_MISMATCH: return "stack-mismatch";
        case REG_LOWER_TOO_MANY_REGISTERS: return "too-many-registers";
        case REG_LOWER_JUMP_TOO_FAR: return "jump-too-far";
        case REG_LOWER_OOM: return "out-of-memory";
        default: return "unknown";
    }
}
